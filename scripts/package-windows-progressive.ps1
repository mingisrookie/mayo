# SPDX-License-Identifier: BSD-2-Clause
# Downstream Windows progressive-loading package helper. Does not create tags or publish releases.
# Run from a configured MSVC shell after building all Release targets.
[CmdletBinding()]
param(
    [ValidateSet('Test', 'Package')][string]$Phase = 'Package',
    [Parameter(Mandatory)][string]$BuildDirectory,
    [Parameter(Mandatory)][string]$QtRoot,
    [Parameter(Mandatory)][string]$OcctRoot,
    [Parameter(Mandatory)][string]$OcctDistribution,
    [string]$MesaRoot,
    [string]$BaselineDirectory,
    [string]$V5BaselineDirectory,
    [Parameter(Mandatory)][ValidatePattern('^v\d+\.\d+\.\d+-progressive\.\d+$')][string]$ReleaseTag,
    [string]$OutputDirectory = 'release-output'
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
if (!$IsWindows) { throw 'This helper requires Windows and PowerShell 7.' }
$source = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$build = (Resolve-Path $BuildDirectory).Path
$bin = Join-Path $build 'Release'
$QtRoot = (Resolve-Path $QtRoot).Path
$OcctRoot = (Resolve-Path $OcctRoot).Path
$OcctDistribution = (Resolve-Path $OcctDistribution).Path
New-Item $OutputDirectory -ItemType Directory -Force | Out-Null
$output = (Resolve-Path $OutputDirectory).Path
$evidence = Join-Path $output 'evidence'
New-Item $evidence -ItemType Directory -Force | Out-Null

function Invoke-Logged([string]$Executable, [string[]]$Arguments, [string]$Log) {
    & $Executable @Arguments 2>&1 | Tee-Object -FilePath $Log
    if ($LASTEXITCODE -ne 0) { throw "$Executable failed with exit code $LASTEXITCODE (see $Log)." }
}

function Invoke-GuiLogged([string]$Executable, [string[]]$Arguments, [string]$Log, [int]$TimeoutSeconds = 180) {
    # GUI executables need explicit completion handling; use ArgumentList so paths
    # containing spaces stay intact, and drain both pipes while the application runs.
    $start = [System.Diagnostics.ProcessStartInfo]::new()
    $start.FileName = $Executable
    $start.WorkingDirectory = $build
    $start.UseShellExecute = $false
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    foreach ($argument in $Arguments) { $start.ArgumentList.Add($argument) }
    $process = [System.Diagnostics.Process]::new()
    $process.StartInfo = $start
    try {
        if (!$process.Start()) { throw "Could not start $Executable." }
        $stdout = $process.StandardOutput.ReadToEndAsync()
        $stderr = $process.StandardError.ReadToEndAsync()
        $finished = $process.WaitForExit($TimeoutSeconds * 1000)
        if (!$finished) {
            $process.Kill($true)
            $process.WaitForExit()
        }
        ($stdout.GetAwaiter().GetResult() + "`n" + $stderr.GetAwaiter().GetResult()) |
            Set-Content $Log -Encoding utf8
        if (!$finished) { throw "$Executable timed out after $TimeoutSeconds seconds (see $Log)." }
        if ($process.ExitCode -ne 0) { throw "$Executable failed with exit code $($process.ExitCode) (see $Log)." }
    }
    finally { $process.Dispose() }
}

function Read-VerifiedLoadingReport([string]$Path, [long]$ExpectedInstances, [bool]$ExpectedCacheHit, [long]$ExpectedProducts) {
    if (!(Test-Path $Path)) { throw "The GUI did not write its loading report: $Path" }
    $report = Get-Content $Path -Raw | ConvertFrom-Json
    if ($report.schema -ne 1 -or $report.status -ne 'complete' -or !$report.progressive `
        -or $report.occt_version -ne '7.9.3') {
        throw "The GUI did not complete progressive loading successfully: $Path"
    }
    if ($report.exact_instances -ne $ExpectedInstances) {
        throw "Unexpected final instance count ($($report.exact_instances), expected $ExpectedInstances): $Path"
    }
    if ($null -eq $report.first_frame_ms -or $report.first_frame_ms -lt 0) {
        throw "The GUI did not report an actual rendered model frame: $Path"
    }
    if ($report.preview_instances -le 0) {
        throw "The GUI did not display any progressive preview instances: $Path"
    }
    if (!$report.preview_before_worker_complete) {
        throw "The GUI did not render a preview before its import worker completed: $Path"
    }
    if ($null -eq $report.ready_ms -or $report.ready_ms -lt 0) {
        throw "The GUI did not report when the exact model became ready: $Path"
    }
    if ([bool]$report.preview_cache_hit -ne $ExpectedCacheHit) {
        throw "Unexpected preview cache state: $Path"
    }
    if (!$ExpectedCacheHit -and !$report.preview_cache_saved) {
        throw "The cold GUI run did not save a reusable preview: $Path"
    }
    if (!$ExpectedCacheHit) {
        # A preview during final meshing does not fix first-open geometry waits.
        # Check the actual first rendered frame against both conversion time and
        # completed product count. The cold run starts with an empty cache.
        if ($report.geometry_total_products -ne $ExpectedProducts -or $ExpectedProducts -le 1 `
            -or $null -eq $report.geometry_completed_at_first_frame -or $report.geometry_completed_at_first_frame -le 0 `
            -or $report.geometry_completed_at_first_frame -ge $report.geometry_total_products `
            -or $null -eq $report.geometry_complete_ms -or $report.geometry_complete_ms -le $report.first_frame_ms `
            -or !$report.first_frame_before_geometry_complete) {
            throw "The cold GUI run did not render geometry while later products were still converting: $Path"
        }
    }
    # Timing regression checks below compare the same public fixture on the same
    # runner; these measurements are not a speed guarantee for industrial models.
    return $report
}

function Assert-VerifiedPreviewConcurrency($Report, [bool]$Serial) {
    $workers = [long]$Report.preview_worker_count
    if (($Serial -and $workers -ne 0) -or (!$Serial -and ($workers -lt 1 -or $workers -gt 4))) {
        throw 'Unexpected preview mesh worker configuration.'
    }
    $activeLimit = [Math]::Max(1, $workers)
    if ($Report.preview_peak_active_jobs -lt 1 -or $Report.preview_peak_active_jobs -gt $activeLimit `
        -or $Report.preview_max_inflight_jobs -lt 1 -or $Report.preview_max_inflight_jobs -gt $activeLimit `
        -or $Report.preview_peak_inflight_jobs -lt $Report.preview_peak_active_jobs `
        -or $Report.preview_peak_inflight_jobs -gt $Report.preview_max_inflight_jobs `
        -or $Report.preview_mesh_jobs -ne ($Report.geometry_total_products - 1) `
        -or $Report.preview_mesh_jobs_before_geometry_complete -le 0 `
        -or $Report.preview_mesh_jobs_before_geometry_complete -gt $Report.preview_mesh_jobs `
        -or $null -eq $Report.preview_pipeline_wait_ms -or $Report.preview_pipeline_wait_ms -lt 0 `
        -or $Report.ready_ms -le 0) {
        throw "Preview mesh execution check failed: workers=$workers; active=$($Report.preview_peak_active_jobs); inflight=$($Report.preview_peak_inflight_jobs)/$($Report.preview_max_inflight_jobs); pooled jobs=$($Report.preview_mesh_jobs); early starts=$($Report.preview_mesh_jobs_before_geometry_complete); ready=$($Report.ready_ms) ms."
    }
    # Active counts cover the compute call only, excluding publication waits.
    # This proves real concurrent mesh computation when multiple workers exist.
    # The first product is synchronous before the pool starts, hence total - 1 jobs.
    if (!$Serial -and $workers -gt 1 -and $Report.preview_peak_active_jobs -le 1) {
        throw "Configured $workers preview workers but compute peak was $($Report.preview_peak_active_jobs); mesh compute sum=$($Report.conversion_preview_ms) ms, pipeline wait=$($Report.preview_pipeline_wait_ms) ms."
    }
}

function Assert-OptimizedLoadingStages($Report) {
    foreach ($field in @('document_ready_ms', 'exact_publication_ms', 'presentation_complete_ms',
        'final_presentation_ms', 'bulk_final_mesh_ms', 'cache_snapshot_ms', 'progressive_redraws',
        'final_progressive_redraws', 'worker_complete_ms', 'ready_ms', 'total_ms',
        'final_frame_ms', 'full_frame_ready_ms')) {
        if ($null -eq $Report.$field -or [double]$Report.$field -lt 0) {
            throw "Missing or invalid optimized loading stage: $field"
        }
    }
    # Source ownership ends before publication. Cache I/O may finish before or
    # after the UI starts publishing, but ready must include both completions.
    if ($Report.document_ready_ms -gt $Report.exact_publication_ms `
        -or $Report.document_ready_ms -gt $Report.worker_complete_ms `
        -or $Report.exact_publication_ms -gt $Report.presentation_complete_ms `
        -or $Report.presentation_complete_ms -gt $Report.ready_ms `
        -or $Report.worker_complete_ms -gt $Report.ready_ms `
        -or $Report.ready_ms -gt $Report.total_ms `
        -or $Report.final_frame_status -ne 'observed' `
        -or $Report.final_frame_ms -lt $Report.presentation_complete_ms `
        -or $Report.full_frame_ready_ms -gt $Report.total_ms `
        -or [Math]::Abs($Report.full_frame_ready_ms - [Math]::Max($Report.ready_ms, $Report.final_frame_ms)) -gt 0.001 `
        -or [Math]::Abs($Report.final_presentation_ms - ($Report.presentation_complete_ms - $Report.exact_publication_ms)) -gt 0.001 `
        -or $Report.final_progressive_redraws -ne 1 -or $Report.progressive_redraws -lt 1) {
        throw 'Optimized loading stage order or coalesced final redraw verification failed.'
    }
}

function Assert-StreamingPreviewCache($Report, [bool]$ExpectedHit) {
    if (!$Report.cache_enabled -or $Report.cache_format_version -ne 2 `
        -or !$Report.cache_temporary_preview_only -or !$Report.cache_source_self_contained `
        -or $Report.preview_cache_hit -ne $ExpectedHit -or $Report.cache_content_kind -ne 'conversion-preview' `
        -or $Report.cached_preview_products -ne 64 -or $Report.cached_preview_instances -ne 512 `
        -or $Report.cached_preview_triangles -le 0 `
        -or $Report.cache_file_bytes -le 0 -or $Report.cache_file_bytes -gt $Report.cache_file_limit_bytes `
        -or $Report.cache_decoded_bytes -le 0 -or $Report.cache_decoded_bytes -gt $Report.cache_decoded_limit_bytes `
        -or $Report.cache_file_limit_bytes -ne 1GB -or $Report.cache_decoded_limit_bytes -ne 512MB `
        -or $Report.cache_queue_limit_bytes -ne 32MB -or $Report.cache_packet_limit_bytes -ne 256MB) {
        throw 'Streaming preview-cache format, content, counts or independent size budgets failed.'
    }
    foreach ($field in @('cache_queue_wait_ms', 'cache_writer_lifetime_ms', 'cache_checksum_ms',
        'cache_validation_ms', 'cache_decode_ms', 'cache_publish_ms', 'cache_read_ms', 'cache_write_ms')) {
        if ($null -eq $Report.$field -or [double]$Report.$field -lt 0) {
            throw "Invalid streaming cache stage: $field"
        }
    }
    if ($ExpectedHit) {
        if ($Report.cache_read_code -ne 'hit' -or $Report.preview_cache_saved `
            -or $Report.cache_write_code -ne 'not-required-cache-hit') {
            throw 'The warm process did not consume the validated v2 cache.'
        }
    }
    elseif (!$Report.preview_cache_saved -or $Report.cache_read_code -ne 'not-found' `
        -or $Report.cache_write_code -ne 'saved' -or $Report.cache_processed_products -ne 64 `
        -or $Report.cache_processed_instances -ne 512 -or $Report.cache_written_bytes -ne $Report.cache_file_bytes `
        -or $Report.cache_peak_queued_bytes -le 0 `
        -or $Report.cache_peak_queued_bytes -gt [Math]::Max($Report.cache_queue_limit_bytes, $Report.cache_decoded_limit_bytes) `
        -or $Report.cache_peak_packet_bytes -le 0 -or $Report.cache_peak_packet_bytes -gt $Report.cache_packet_limit_bytes) {
        # One oversized retained snapshot may occupy an otherwise empty queue;
        # its decoded-memory budget still applies independently of packet bytes.
        throw 'The cold process did not commit a bounded, complete streaming preview cache.'
    }
}

function Get-ComparisonBaselineConfiguration([string]$Tag) {
    switch ($Tag) {
        'v0.11.0-progressive.3' { return [pscustomobject]@{
            tag = $Tag; commit = '7f8b344e75b0bf71cb2eab38b76f49c2aad27df0'
            sha256 = 'b6b2d63986f137b88cf421ec02f8e475058de1465e1f2959308d2e88a666eb8d'
            folder = 'previous-release-comparison'; suffix = 'v3'
        } }
        'v0.11.0-progressive.5' { return [pscustomobject]@{
            tag = $Tag; commit = '0ed27bf70b7eb8a64aa6361166b6bcfb9146ff2d'
            sha256 = 'b7717b27ab2a13bda53fb066f903c760063b47a96c9c3dbc6f957b030b69d997'
            folder = 'v5-release-comparison'; suffix = 'v5'
        } }
        default { throw "Unsupported comparison baseline: $Tag" }
    }
}

function Assert-PreviewDiagnosticEvents([string]$ReportPath, [long]$EmptyProductEntity = 0, [switch]$SaveEvidence) {
    $eventsPath = "$ReportPath.events.jsonl"
    if (!(Test-Path $eventsPath)) { throw "Missing immediate loading diagnostics: $eventsPath" }
    $events = @(Get-Content $eventsPath | Where-Object { ![string]::IsNullOrWhiteSpace($_) } |
        ForEach-Object { $_ | ConvertFrom-Json })
    if ($events.Count -eq 0) { throw "Empty loading diagnostics: $eventsPath" }
    if ($events[0].event -ne 'load_started' -or [string]::IsNullOrWhiteSpace($events[0].file)) {
        throw "Loading diagnostics did not record the source at startup: $eventsPath"
    }
    $isNonnegativeNumber = { param($value)
        ($value -is [int] -or $value -is [long] -or $value -is [double] -or $value -is [decimal]) `
            -and ![double]::IsNaN([double]$value) -and ![double]::IsInfinity([double]$value) -and $value -ge 0
    }
    $lastElapsed = -1.0
    foreach ($event in $events) {
        if (!(& $isNonnegativeNumber $event.elapsed_ms) -or $event.elapsed_ms -lt $lastElapsed `
            -or [string]::IsNullOrWhiteSpace($event.event)) {
            throw "Invalid immediate loading event: $eventsPath"
        }
        $lastElapsed = [double]$event.elapsed_ms
    }
    $messages = @($events | Where-Object { $_.PSObject.Properties['message'] })
    $fallbacks = @($messages | Where-Object { ([string]$_.message).Contains('[STEP preview fallback]') })
    $skips = @($messages | Where-Object { ([string]$_.message).Contains('[STEP preview skipped empty root]') })
    if ($fallbacks.Count -ne 0) { throw "A supported GUI fixture unexpectedly fell back from STEP previews: $eventsPath" }
    if ($EmptyProductEntity -gt 0) {
        $entityPattern = '#' + [string]$EmptyProductEntity + '(?![0-9])'
        if (@($skips | Where-Object { $_.message -match $entityPattern }).Count -eq 0) {
            throw "The empty-root diagnostic omitted the actual STEP #$EmptyProductEntity identifier: $eventsPath"
        }
    }
    elseif ($skips.Count -ne 0) {
        throw "The ordinary GUI fixture unexpectedly skipped an empty root: $eventsPath"
    }

    $report = Get-Content $ReportPath -Raw | ConvertFrom-Json
    if ($report.status -ne 'complete' -or !(& $isNonnegativeNumber $report.total_ms) `
        -or $lastElapsed -gt $report.total_ms + 0.001 `
        -or [IO.Path]::GetFullPath($events[0].file) -ne [IO.Path]::GetFullPath($report.file) `
        -or [string]::IsNullOrWhiteSpace($report.diagnostic_log) `
        -or [IO.Path]::GetFileName($report.diagnostic_log) -ne [IO.Path]::GetFileName($eventsPath)) {
        throw "Immediate diagnostics do not belong to this completed loading session: $eventsPath"
    }
    # The recorded directory belongs to the producer's runner; artifacts may be
    # downloaded elsewhere. Match the sidecar name and its actual payload above.
    $firstFrames = @($events | Where-Object event -eq 'first_model_frame')
    if ($firstFrames.Count -ne 1) { throw "Expected one immediate first rendered model frame: $eventsPath" }
    $first = $firstFrames[0]
    foreach ($field in @('first_frame_ms', 'geometry_completed_at_first_frame', 'geometry_total_products',
        'preview_instances', 'exact_instances')) {
        if (!(& $isNonnegativeNumber $first.$field)) { throw "Invalid first-frame field $field`: $eventsPath" }
    }
    foreach ($field in @('geometry_completed_at_first_frame', 'geometry_total_products', 'preview_instances', 'exact_instances')) {
        if ([double]$first.$field -ne [Math]::Floor([double]$first.$field)) {
            throw "Nonintegral first-frame count $field`: $eventsPath"
        }
    }
    if ([Math]::Abs($first.first_frame_ms - $report.first_frame_ms) -gt 0.001 `
        -or $first.elapsed_ms + 0.001 -lt $first.first_frame_ms `
        -or $first.geometry_completed_at_first_frame -ne $report.geometry_completed_at_first_frame `
        -or $first.geometry_completed_at_first_frame -gt $first.geometry_total_products `
        -or $first.geometry_total_products -gt $report.geometry_total_products `
        -or (!$report.preview_cache_hit -and $first.geometry_total_products -ne $report.geometry_total_products) `
        -or $first.preview_instances -gt $report.preview_instances -or $first.exact_instances -gt $report.exact_instances `
        -or ($report.progressive -and $first.preview_instances + $first.exact_instances -le 0) `
        -or $first.before_geometry_complete_at_observation -isnot [bool]) {
        throw "Immediate first-frame clock or geometry counts disagree with the final report: $eventsPath"
    }
    # A warm cache can render before the STEP reader knows the product total.
    # Only the observed count is frozen; do not replace an observed zero total
    # with a count learned later, or compare this clock with interaction traces.
    $beforeGeometryComplete = $first.before_geometry_complete_at_observation `
        -and $null -ne $report.geometry_complete_ms -and $report.geometry_complete_ms -ge 0 `
        -and $first.first_frame_ms -lt $report.geometry_complete_ms
    if ([bool]$report.first_frame_before_geometry_complete -ne [bool]$beforeGeometryComplete) {
        throw "Immediate first-frame completion boundary disagrees with the final report: $eventsPath"
    }
    $finalFrames = @($events | Where-Object event -eq 'final_model_frame')
    if ($report.final_frame_status -eq 'observed') {
        if ($finalFrames.Count -ne 1) { throw "Expected one immediate complete-model frame: $eventsPath" }
        $final = $finalFrames[0]
        if (!(& $isNonnegativeNumber $final.final_frame_ms) `
            -or [Math]::Abs($final.final_frame_ms - $report.final_frame_ms) -gt 0.001 `
            -or $final.elapsed_ms + 0.001 -lt $final.final_frame_ms `
            -or $final.final_frame_ms -lt $first.first_frame_ms `
            -or $final.exact_instances -ne $report.exact_instances) {
            throw "Immediate complete-model frame disagrees with the final report: $eventsPath"
        }
    }
    elseif ($finalFrames.Count -ne 0) { throw "Unobserved final-frame report contradicts its immediate event: $eventsPath" }

    $stages = @($events | Where-Object event -eq 'import_stage_finished')
    $stageNames = @('read', 'transfer', 'post_process', 'publish')
    if ($stages.Count -ne $stageNames.Count) { throw "Missing or duplicate import-stage events: $eventsPath" }
    $stageReportFields = @{ read = 'read_ms'; transfer = 'transfer_ms'; post_process = 'mesh_ms' }
    for ($index = 0; $index -lt $stageNames.Count; ++$index) {
        $stage = $stages[$index]
        if ($stage.stage -ne $stageNames[$index] -or !(& $isNonnegativeNumber $stage.duration_ms)) {
            throw "Import-stage events are incomplete or out of order: $eventsPath"
        }
        if ($stageReportFields.ContainsKey($stage.stage)) {
            $field = $stageReportFields[$stage.stage]
            if (!(& $isNonnegativeNumber $report.$field) `
                -or [Math]::Abs($stage.duration_ms - $report.$field) -gt 0.001) {
                throw "Import-stage duration disagrees with $field`: $eventsPath"
            }
        }
    }
    # Worker Publish is distinct from GUI tree_publish_ms. It has no matching
    # final duration field, so verify its presence/order without inventing one.
    $meshPairs = New-Object 'System.Collections.Generic.List[object]'
    $openMesh = $null
    foreach ($event in $events) {
        if ($event.event -eq 'final_mesh_started') {
            if ($null -ne $openMesh) { throw "Overlapping final mesh starts: $eventsPath" }
            if ($event.elapsed_ms -lt $stages[1].elapsed_ms) { throw "Final mesh began before transfer completed: $eventsPath" }
            if (!(& $isNonnegativeNumber $event.mesh_call_index) -or $event.mesh_call_index -le 0 `
                -or [Math]::Floor($event.mesh_call_index) -ne $event.mesh_call_index `
                -or $event.mesh_call_index -ne ($meshPairs.Count + 1)) {
                throw "Invalid final mesh call index: $eventsPath"
            }
            $openMesh = $event
        }
        elseif ($event.event -eq 'final_mesh_finished') {
            if ($null -eq $openMesh -or $event.completed -isnot [bool] -or !$event.completed `
                -or $event.failed -isnot [bool] -or $event.failed -or $event.aborted -isnot [bool] -or $event.aborted `
                -or !(& $isNonnegativeNumber $event.mesh_call_index) -or $event.mesh_call_index -le 0 `
                -or [Math]::Floor($event.mesh_call_index) -ne $event.mesh_call_index `
                -or $event.mesh_call_index -ne $openMesh.mesh_call_index `
                -or !(& $isNonnegativeNumber $event.duration_ms) -or $event.elapsed_ms -gt $stages[2].elapsed_ms) {
                throw "Unmatched, incomplete or invalid final mesh completion: $eventsPath"
            }
            $meshPairs.Add([pscustomobject]@{
                mesh_call_index = $openMesh.mesh_call_index
                started_elapsed_ms = $openMesh.elapsed_ms; finished_elapsed_ms = $event.elapsed_ms
                duration_ms = $event.duration_ms; completed = $event.completed; failed = $event.failed; aborted = $event.aborted
            })
            $openMesh = $null
        }
    }
    if ($null -ne $openMesh -or ($report.progressive -and $meshPairs.Count -eq 0)) {
        throw "A completed progressive run left final meshing unpaired: $eventsPath"
    }
    if ($report.progressive) {
        $meshTotal = ($meshPairs | Measure-Object -Property duration_ms -Sum).Sum
        if ($report.final_mesh_calls -ne $meshPairs.Count -or !(& $isNonnegativeNumber $report.bulk_final_mesh_ms) `
            -or [Math]::Abs($meshTotal - $report.bulk_final_mesh_ms) -gt 0.001 `
            -or $meshTotal -gt $stages[2].duration_ms + 0.001) {
            throw "Final mesh durations disagree with the final stage report: $eventsPath"
        }
    }
    # Whole-root and connected-component batches are both valid strategies.
    # These gates require completed work, not a particular batching decision.
    if ($SaveEvidence) {
        @{
            schema = 1; passed = $true; source = [IO.Path]::GetFullPath($eventsPath)
            clock = 'Import-session steady clock; elapsed_ms is event emission and frame payload is actual observation'
            event_count = $events.Count; first_model_frame = $first; final_model_frames = $finalFrames
            import_stages = $stages; final_mesh_pairs = $meshPairs.ToArray()
            final_mesh_pair_boundary = 'Outer computeFinal calls matched by mesh_call_index; strategy and batch count are not prescribed'
            whole_root_or_batched_allowed = $true
        } | ConvertTo-Json -Depth 8 | Set-Content "$ReportPath.events-verified.json" -Encoding utf8
    }
}

function Get-Median([double[]]$Values) {
    if ($Values.Count -eq 0) { throw 'Cannot calculate a median without samples.' }
    $ordered = @($Values | Sort-Object)
    $middle = [int][Math]::Floor($ordered.Count / 2)
    if ($ordered.Count % 2 -eq 1) { return $ordered[$middle] }
    return ($ordered[$middle - 1] + $ordered[$middle]) / 2.0
}

function Assert-PreviousReleaseComparison($Comparison, [string]$BaselineTag = 'v0.11.0-progressive.3') {
    $baseline = Get-ComparisonBaselineConfiguration $BaselineTag
    if ($Comparison.schema -ne 1 -or $Comparison.commit -ne $commit -or $Comparison.tag -ne $ReleaseTag `
        -or $Comparison.baseline.tag -ne $baseline.tag `
        -or $Comparison.baseline.commit -ne $baseline.commit `
        -or $Comparison.baseline.archive_sha256 -ne $baseline.sha256 `
        -or $Comparison.rounds -ne 5 -or $Comparison.fixture.products -ne 64 -or $Comparison.fixture.instances -ne 512) {
        throw 'Previous-release comparison provenance does not match this build.'
    }
    $previous = @($Comparison.runs | Where-Object mode -eq 'previous')
    $current = @($Comparison.runs | Where-Object mode -eq 'current')
    if ($previous.Count -ne 5 -or $current.Count -ne 5 -or @($Comparison.runs).Count -ne 10) {
        throw 'The previous-release comparison requires five samples of each version.'
    }
    foreach ($set in @(@{ Name = 'previous'; Runs = $previous }, @{ Name = 'current'; Runs = $current })) {
        if (@(Compare-Object @(1, 2, 3, 4, 5) @($set.Runs | ForEach-Object round | Sort-Object)).Count -ne 0) {
            throw "Invalid comparison rounds: $($set.Name)"
        }
        foreach ($run in $set.Runs) {
            $report = $run.report
            if ($report.status -ne 'complete' -or !$report.progressive -or $report.preview_cache_hit `
                -or !$report.preview_cache_saved -or $report.exact_instances -ne 512 `
                -or !$report.first_frame_before_geometry_complete -or $report.geometry_total_products -ne 64 `
                -or $report.geometry_completed_at_first_frame -le 0 -or $report.geometry_completed_at_first_frame -ge 64 `
                -or $null -eq $report.first_frame_ms -or $report.first_frame_ms -lt 0 `
                -or $null -eq $report.geometry_complete_ms -or $report.first_frame_ms -ge $report.geometry_complete_ms `
                -or $null -eq $report.ready_ms -or $report.ready_ms -le 0 `
                -or $null -eq $report.process_cpu_ms -or $report.process_cpu_ms -lt 0 `
                -or $null -eq $report.total_ms -or $report.total_ms -le 0 `
                -or $report.process_peak_memory_bytes -le 0) {
                throw "Incomplete cold-cache comparison run: $($set.Name)/$($run.round)"
            }
            if ($set.Name -eq 'current') {
                Assert-OptimizedLoadingStages $report
                Assert-StreamingPreviewCache $report $false
            }
        }
    }
    # Recalculate from the retained raw runs; do not trust only a saved pass flag.
    $previousReady = Get-Median @($previous | ForEach-Object { [double]$_.report.ready_ms })
    $currentReady = Get-Median @($current | ForEach-Object { [double]$_.report.ready_ms })
    $previousFirst = Get-Median @($previous | ForEach-Object { [double]$_.report.first_frame_ms })
    $currentFirst = Get-Median @($current | ForEach-Object { [double]$_.report.first_frame_ms })
    $firstLimit = [Math]::Max(1.25 * $previousFirst, $previousFirst + 50.0)
    $readyLimit = if ($BaselineTag -eq 'v0.11.0-progressive.3') { 0.9 * $previousReady }
        else { [Math]::Max(1.10 * $previousReady, $previousReady + 50.0) }
    if ($currentReady -gt $readyLimit) {
        throw "Full-model ready comparison failed against $BaselineTag ($currentReady ms > $readyLimit ms, five-run medians)."
    }
    if ($currentFirst -gt $firstLimit) {
        throw "The optimized build regressed first-frame latency ($currentFirst ms > $firstLimit ms, five-run medians)."
    }
}

function Invoke-PreviousReleaseComparison([string]$BaselineBin, [string]$Sample, $Fixture, [string]$EvidenceDirectory,
        [string]$BaselineTag = 'v0.11.0-progressive.3') {
    $baseline = Get-ComparisonBaselineConfiguration $BaselineTag
    $baselineInfo = Get-Content (Join-Path $BaselineBin 'BUILD-INFO.json') -Raw | ConvertFrom-Json
    if ($baselineInfo.tag -ne $baseline.tag `
        -or $baselineInfo.commit -ne $baseline.commit `
        -or $baselineInfo.qt -ne '5.15.2' -or $baselineInfo.occt -ne '7.9.3') {
        throw "The comparison baseline is not the verified $BaselineTag portable release."
    }
    $comparisonDirectory = Join-Path $EvidenceDirectory $baseline.folder
    New-Item $comparisonDirectory -ItemType Directory | Out-Null
    $baselineBackup = Join-Path $output "baseline-mesa-overlay-backup-$($baseline.suffix)"
    New-Item $baselineBackup -ItemType Directory | Out-Null
    $baselineOverlay = @()
    $originalCache = $env:MAYO_PREVIEW_CACHE_DIR
    try {
        # Both executables use the same pinned Mesa driver on this runner. The
        # original portable archive remains checksum-verified; this overlay is
        # confined to its extracted benchmark copy and is restored afterwards.
        foreach ($file in Get-ChildItem $MesaRoot -File) {
            $destination = Join-Path $BaselineBin $file.Name
            $existed = Test-Path $destination
            if ($existed) { Copy-Item $destination (Join-Path $baselineBackup $file.Name) }
            $baselineOverlay += [pscustomobject]@{ Name = $file.Name; Existed = $existed }
            Copy-Item $file.FullName $destination -Force
        }
        function Invoke-ComparisonRun([string]$Mode, [int]$Round) {
            $id = "$Mode-$Round"
            $runCache = Join-Path $output "gui-preview-cache-comparison-$($baseline.suffix)-$id"
            if (Test-Path $runCache) { throw "Comparison requires an empty preview cache: $id" }
            New-Item $runCache -ItemType Directory | Out-Null
            $env:MAYO_PREVIEW_CACHE_DIR = $runCache
            $executable = if ($Mode -eq 'previous') { Join-Path $BaselineBin 'mayo.exe' } else { Join-Path $bin 'mayo.exe' }
            $reportPath = Join-Path $comparisonDirectory "$id.json"
            Invoke-GuiLogged $executable @('--loading-report', $reportPath, '--quit-after-load', $Sample) `
                (Join-Path $comparisonDirectory "$id.log")
            $report = Read-VerifiedLoadingReport $reportPath $Fixture.instances $false $Fixture.products
            if ($Mode -eq 'current') {
                Assert-OptimizedLoadingStages $report
                Assert-StreamingPreviewCache $report $false
                Assert-PreviewDiagnosticEvents $reportPath -SaveEvidence
            }
            return $report
        }
        # Warm the filesystem and executable/DLL pages for both versions before
        # measuring. Every warmup and measured run still uses a fresh application
        # preview cache, so first-open geometry conversion is always exercised.
        Invoke-ComparisonRun 'previous' 0 | Out-Null
        Invoke-ComparisonRun 'current' 0 | Out-Null
        $runs = @()
        for ($round = 1; $round -le 5; ++$round) {
            $order = if ($round % 2 -eq 1) { @('previous', 'current') } else { @('current', 'previous') }
            foreach ($mode in $order) {
                $report = Invoke-ComparisonRun $mode $round
                $runs += [pscustomobject]@{ mode = $mode; round = $round; report = $report }
                Write-Host ('Comparison {0}/{1}: first {2:N2} ms; full ready {3:N2} ms; CPU {4:N2} ms; peak {5:N1} MiB' -f `
                    $mode, $round, $report.first_frame_ms, $report.ready_ms, $report.process_cpu_ms,
                    ([double]$report.process_peak_memory_bytes / 1MB))
            }
        }
        $medians = @{}
        foreach ($mode in @('previous', 'current')) {
            $reports = @($runs | Where-Object mode -eq $mode | ForEach-Object report)
            $medians[$mode] = [ordered]@{}
            foreach ($field in @('first_frame_ms', 'geometry_complete_ms', 'ready_ms', 'worker_complete_ms',
                'total_ms', 'process_cpu_ms', 'process_peak_memory_bytes', 'mesh_ms', 'tree_publish_ms',
                'presentation_cpu_ms', 'cache_write_ms', 'first_frame_handoff_ms')) {
                $medians[$mode][$field] = Get-Median @($reports | ForEach-Object { [double]$_.$field })
            }
            $medians[$mode]['average_cpu_core_equivalents'] = Get-Median @($reports | ForEach-Object {
                [double]$_.process_cpu_ms / [double]$_.total_ms
            })
            if ($mode -eq 'current') {
                foreach ($field in @('document_ready_ms', 'exact_publication_ms', 'presentation_complete_ms',
                    'final_presentation_ms', 'bulk_final_mesh_ms', 'cache_snapshot_ms', 'progressive_redraws',
                    'final_progressive_redraws', 'final_frame_ms', 'full_frame_ready_ms',
                    'cache_queue_wait_ms', 'cache_writer_lifetime_ms', 'cache_checksum_ms',
                    'cache_validation_ms', 'cache_decode_ms', 'cache_publish_ms', 'cache_read_ms',
                    'cache_file_bytes', 'cache_decoded_bytes', 'cache_peak_queued_bytes', 'cache_peak_packet_bytes')) {
                    $medians[$mode][$field] = Get-Median @($reports | ForEach-Object { [double]$_.$field })
                }
            }
        }
        $comparison = [pscustomobject]@{
            schema = 1; commit = $commit; tag = $ReleaseTag; rounds = 5
            baseline = @{
                tag = $baselineInfo.tag; commit = $baselineInfo.commit
                archive_sha256 = $baseline.sha256
            }
            fixture = @{
                file = $Fixture.file; products = $Fixture.products; instances = $Fixture.instances
                sha256 = (Get-FileHash $Sample -Algorithm SHA256).Hash.ToLowerInvariant()
            }
            methodology = 'Same runner, fixture and Mesa driver; fresh preview cache each run; both versions filesystem-warmed; five alternating pairs; medians.'
            runs = $runs; medians = $medians
            ready_ratio = $medians.current.ready_ms / $medians.previous.ready_ms
            ready_improvement_percent = 100.0 * (1.0 - $medians.current.ready_ms / $medians.previous.ready_ms)
            ready_limit_ms = $(if ($BaselineTag -eq 'v0.11.0-progressive.3') { 0.9 * $medians.previous.ready_ms }
                else { [Math]::Max(1.10 * $medians.previous.ready_ms, $medians.previous.ready_ms + 50.0) })
            first_frame_limit_ms = [Math]::Max(1.25 * $medians.previous.first_frame_ms, $medians.previous.first_frame_ms + 50.0)
            ready_guard = $(if ($BaselineTag -eq 'v0.11.0-progressive.3') { 'current median ready <= 0.9 * progressive.3 median ready' }
                else { 'current median ready <= max(1.10 * progressive.5 median ready, progressive.5 median ready + 50 ms)' })
            first_frame_guard = "current median first frame <= max(1.25 * $BaselineTag median first frame, $BaselineTag median first frame + 50 ms)"
            ready_endpoint = 'Import worker and exact presentation/tree complete; ready_ms excludes waiting for the final rendered frame.'
            full_frame_comparison = 'Unavailable: historical releases do not report final_frame_ms/full_frame_ready_ms; current values are reported separately, never substituted for baseline ready_ms.'
            scope = 'Public synthetic fixture; custom release history, not the official Mayo baseline or an industrial model speed guarantee.'
            runner_logical_processors = [int]$env:NUMBER_OF_PROCESSORS
        }
        $comparison | ConvertTo-Json -Depth 12 |
            Set-Content (Join-Path $comparisonDirectory 'comparison-summary.json') -Encoding utf8
        Write-Host ('Previous-release comparison: full ready {0:N2} -> {1:N2} ms ({2:N1}% less); first frame {3:N2} -> {4:N2} ms (five-run medians).' -f `
            $medians.previous.ready_ms, $medians.current.ready_ms, $comparison.ready_improvement_percent,
            $medians.previous.first_frame_ms, $medians.current.first_frame_ms)
        Assert-PreviousReleaseComparison $comparison $BaselineTag
        return $comparison
    }
    finally {
        $env:MAYO_PREVIEW_CACHE_DIR = $originalCache
        foreach ($entry in $baselineOverlay) {
            $destination = Join-Path $BaselineBin $entry.Name
            if ($entry.Existed) { Copy-Item (Join-Path $baselineBackup $entry.Name) $destination -Force }
            else { Remove-Item $destination -Force -ErrorAction SilentlyContinue }
        }
        Remove-Item $baselineBackup -Recurse -Force
    }
}

function Get-CmakeString([string]$Name) {
    $text = Get-Content (Join-Path $build 'OpenCascadeWin_env.cmake') -Raw
    $match = [regex]::Match($text, '(?m)^set\(' + [regex]::Escape($Name) + ' "([^"]+)"\)\s*$')
    if (!$match.Success) { throw "Cannot read $Name from OpenCascadeWin_env.cmake." }
    return $match.Groups[1].Value
}

$resources = (Resolve-Path (Get-CmakeString 'OpenCASCADE_RESOURCE_DIR')).Path
$resourceMap = [ordered]@{
    CSF_SHMessage = 'SHMessage'
    CSF_MDTVTexturesDirectory = 'Textures'
    CSF_ShadersDirectory = 'Shaders'
    CSF_XSMessage = 'XSMessage'
    CSF_TObjMessage = 'TObj'
    CSF_StandardDefaults = 'StdResource'
    CSF_PluginDefaults = 'StdResource'
    CSF_XCAFDefaults = 'StdResource'
    CSF_TObjDefaults = 'StdResource'
    CSF_StandardLiteDefaults = 'StdResource'
    CSF_IGESDefaults = 'XSTEPResource'
    CSF_STEPDefaults = 'XSTEPResource'
    CSF_XmlOcafResource = 'XmlOcafResource'
    CSF_MIGRATION_TYPES = 'StdResource/MigrationSheet.txt'
}
foreach ($relative in $resourceMap.Values) {
    if (!(Test-Path (Join-Path $resources $relative))) { throw "OCCT resource is missing: $relative" }
}

$sampleDirectory = Join-Path $build 'tests/outputs/infinite-faces'
$progressiveSampleDirectory = Join-Path $build 'tests/outputs/progressive'
$kinds = @('cylinder', 'plane', 'cone')
$requiredTests = @('test-app', 'test-base', 'test-graphics', 'test-infinite-face-step-roundtrip',
    'test-progressive-step-fixture', 'test-io', 'test-measure', 'test-view-navigation')
$commit = (git -C $source rev-parse HEAD).Trim()
if ($LASTEXITCODE -ne 0) { throw 'Cannot resolve the build revision.' }

if ($Phase -eq 'Test') {
    if (!$MesaRoot) { throw '-MesaRoot is required for the CI graphics tests.' }
    if (!$BaselineDirectory -or !$V5BaselineDirectory) { throw 'Both progressive.3 and progressive.5 comparison directories are required.' }
    $MesaRoot = (Resolve-Path $MesaRoot).Path
    $BaselineDirectory = (Resolve-Path $BaselineDirectory).Path
    $V5BaselineDirectory = (Resolve-Path $V5BaselineDirectory).Path
    Invoke-Logged (Get-Process -Id $PID).Path @('-NoProfile', '-File', (Join-Path $source 'tests/test_measure_windows_interaction.ps1')) `
        (Join-Path $evidence 'measurement-summary-regression.log')
    @{ commit = $commit; tag = $ReleaseTag; passed = $true; test = 'test_measure_windows_interaction.ps1' } |
        ConvertTo-Json | Set-Content (Join-Path $evidence 'measurement-summary-passed.json') -Encoding utf8
    if (!(Test-Path (Join-Path $MesaRoot 'opengl32.dll'))) { throw 'Mesa opengl32.dll is missing.' }
    $discoveryText = & ctest --test-dir $build -C Release --show-only=json-v1
    if ($LASTEXITCODE -ne 0) { throw 'CTest discovery failed.' }
    $discoveryText | Set-Content (Join-Path $evidence 'ctest-discovery.json') -Encoding utf8
    $discovery = ($discoveryText -join "`n") | ConvertFrom-Json
    $actual = @($discovery.tests | ForEach-Object name | Sort-Object)
    $missingTests = @($requiredTests | Where-Object { $_ -notin $actual })
    if ($missingTests.Count -ne 0) { throw "Missing required CTest targets: $($missingTests -join ', ')" }

    # Mesa is only an overlay for tests. Restore any pre-existing DLLs afterwards;
    # deleting all same-named files could accidentally remove a real OCCT dependency.
    $backup = Join-Path $output 'mesa-overlay-backup'
    New-Item $backup -ItemType Directory -Force | Out-Null
    $overlaid = @()
    $savedEnvironment = @{}
    $cacheDirectory = Join-Path $output 'gui-preview-cache'
    if (Test-Path $cacheDirectory) { throw 'GUI cold-cache verification requires a fresh output directory.' }
    New-Item $cacheDirectory -ItemType Directory | Out-Null
    $environment = @{
        PATH = "$MesaRoot;$bin;$env:PATH"
        QT_PLUGIN_PATH = (Join-Path $bin 'plugins')
        MAYO_PREVIEW_CACHE_DIR = $cacheDirectory
        MAYO_PREVIEW_CACHE = '1'
        MAYO_PROGRESSIVE_LOADING = '1'
        MAYO_PREVIEW_WORKERS = $null
    }
    foreach ($key in $resourceMap.Keys) { $environment[$key] = Join-Path $resources $resourceMap[$key] }
    try {
        foreach ($key in $environment.Keys) {
            $savedEnvironment[$key] = [Environment]::GetEnvironmentVariable($key, 'Process')
            [Environment]::SetEnvironmentVariable($key, $environment[$key], 'Process')
        }
        foreach ($file in Get-ChildItem $MesaRoot -File) {
            $destination = Join-Path $bin $file.Name
            $existed = Test-Path $destination
            if ($existed) { Copy-Item $destination (Join-Path $backup $file.Name) }
            $overlaid += [pscustomobject]@{ Name = $file.Name; Existed = $existed }
            Copy-Item $file.FullName $destination -Force
        }
        $overlaid | ConvertTo-Json | Set-Content (Join-Path $evidence 'ci-only-mesa-files.json') -Encoding utf8
        Invoke-Logged ctest @('--test-dir', $build, '-C', 'Release', '--output-on-failure', '--timeout', '180',
            '--output-junit', (Join-Path $evidence 'ctest.xml')) (Join-Path $evidence 'ctest.log')
        foreach ($capture in @('loading-top.png', 'loading-front.png', 'model-tree-selection.png')) {
            $capturePath = Join-Path $build "tests/outputs/view-navigation/$capture"
            if (!(Test-Path $capturePath) -or (Get-Item $capturePath).Length -eq 0) {
                throw "The real Qt view-navigation test did not capture $capture."
            }
        }

        foreach ($kind in $kinds) {
            $sample = Join-Path $sampleDirectory "box-with-unbounded-$kind.step"
            if (!(Test-Path $sample)) { throw "CTest did not generate $sample." }
            $captureDirectory = Join-Path $evidence "screenshots/$kind"
            New-Item $captureDirectory -ItemType Directory -Force | Out-Null
            Invoke-Logged (Join-Path $bin 'mayo-inspect-infinite-faces.exe') @($sample, $captureDirectory, 'all') `
                (Join-Path $evidence "inspect-$kind.log")
            $stats = Get-Content (Join-Path $captureDirectory 'stats.json') -Raw | ConvertFrom-Json
            if (!$stats.geometry_unchanged -or $stats.occt_version -ne '7.9.3') {
                throw "Geometry preservation or OCCT version check failed: $kind"
            }
            if (@($stats.presentations).Count -ne 5) { throw "Missing presentation captures: $kind" }
            foreach ($presentation in $stats.presentations) {
                $box = $presentation.total_graphics_box
                if ($box.void -or $box.open -or !$box.finite_dimensions -or !$presentation.fit_applied `
                    -or !$presentation.fixed_image_written -or !$presentation.fit_image_written) {
                    throw "Invalid viewport evidence: $kind/$($presentation.name)"
                }
                $expectedDimensions = @(80.0, 60.0, 40.0)
                for ($axis = 0; $axis -lt 3; ++$axis) {
                    if ([Math]::Abs($box.dimensions[$axis] - $expectedDimensions[$axis]) -gt 0.001) {
                        throw "Unexpected graphics bounds: $kind/$($presentation.name)"
                    }
                }
            }
        }
        $fixturePath = Join-Path $progressiveSampleDirectory 'fixture.json'
        if (!(Test-Path $fixturePath)) { throw 'CTest did not generate the progressive assembly manifest.' }
        $fixture = Get-Content $fixturePath -Raw | ConvertFrom-Json
        if ($fixture.file -ne 'nested-512.step' -or $fixture.roots -ne 1 `
            -or $fixture.products -ne 64 -or $fixture.instances -ne 512) {
            throw 'Unexpected progressive assembly fixture.'
        }
        $progressiveSample = Join-Path $progressiveSampleDirectory $fixture.file
        if (!(Test-Path $progressiveSample)) { throw 'The progressive STEP fixture is missing.' }
        $emptyRootFixturePath = Join-Path $progressiveSampleDirectory 'fixture-empty-root.json'
        if (!(Test-Path $emptyRootFixturePath)) { throw 'CTest did not generate the empty-root STEP manifest.' }
        $emptyRootFixture = Get-Content $emptyRootFixturePath -Raw | ConvertFrom-Json
        if ($emptyRootFixture.file -ne 'nested-512-empty-root.step' -or $emptyRootFixture.roots -ne 2 `
            -or $emptyRootFixture.geometryRoots -ne 1 -or $emptyRootFixture.emptyRoots -ne 1 `
            -or $emptyRootFixture.products -ne 64 -or $emptyRootFixture.instances -ne 512 `
            -or $emptyRootFixture.emptyProductEntity -le 0) {
            throw 'Unexpected empty-root STEP regression fixture.'
        }
        $emptyRootSample = Join-Path $progressiveSampleDirectory $emptyRootFixture.file
        if (!(Test-Path $emptyRootSample)) { throw 'The empty-root STEP regression fixture is missing.' }
        $guiEvidence = Join-Path $evidence 'progressive-gui'
        New-Item $guiEvidence -ItemType Directory -Force | Out-Null
        foreach ($mode in @('cold', 'warm')) {
            $reportPath = Join-Path $guiEvidence "$mode.json"
            Invoke-GuiLogged (Join-Path $bin 'mayo.exe') @('--loading-report', $reportPath,
                '--quit-after-load', $progressiveSample) (Join-Path $guiEvidence "$mode.log")
            $verified = Read-VerifiedLoadingReport $reportPath $fixture.instances ($mode -eq 'warm') $fixture.products
            Assert-OptimizedLoadingStages $verified
            Assert-StreamingPreviewCache $verified ($mode -eq 'warm')
            Assert-PreviewDiagnosticEvents $reportPath -SaveEvidence
            if ($mode -eq 'cold') { $coldReport = $verified }
            else { $warmReport = $verified }
        }
        # Compare automatic preview workers with the synchronous control using
        # the same STEP fixture and a separate empty preview cache. The default
        # cold run remains the first process, so this does not warm its cache.
        $serialCacheDirectory = Join-Path $output 'gui-preview-cache-serial'
        if (Test-Path $serialCacheDirectory) { throw 'Serial verification requires a fresh preview cache.' }
        New-Item $serialCacheDirectory -ItemType Directory | Out-Null
        $serialPath = Join-Path $guiEvidence 'serial.json'
        try {
            $env:MAYO_PREVIEW_WORKERS = '0'
            $env:MAYO_PREVIEW_CACHE_DIR = $serialCacheDirectory
            Invoke-GuiLogged (Join-Path $bin 'mayo.exe') @('--loading-report', $serialPath,
                '--quit-after-load', $progressiveSample) (Join-Path $guiEvidence 'serial.log')
        }
        finally {
            $env:MAYO_PREVIEW_WORKERS = $null
            $env:MAYO_PREVIEW_CACHE_DIR = $cacheDirectory
        }
        $serialReport = Read-VerifiedLoadingReport $serialPath $fixture.instances $false $fixture.products
        Assert-OptimizedLoadingStages $serialReport
        Assert-StreamingPreviewCache $serialReport $false
        Assert-PreviewDiagnosticEvents $serialPath -SaveEvidence
        Assert-VerifiedPreviewConcurrency $coldReport $false
        Assert-VerifiedPreviewConcurrency $serialReport $true
        # Keep the legacy loading path as an end-to-end timing control. Its
        # exact_instances counter is not a progressive counter.
        $legacyPath = Join-Path $guiEvidence 'legacy.json'
        try {
            $env:MAYO_PROGRESSIVE_LOADING = '0'
            Invoke-GuiLogged (Join-Path $bin 'mayo.exe') @('--loading-report', $legacyPath,
                '--quit-after-load', $progressiveSample) (Join-Path $guiEvidence 'legacy.log')
        }
        finally { $env:MAYO_PROGRESSIVE_LOADING = '1' }
        $legacyReport = Get-Content $legacyPath -Raw | ConvertFrom-Json
        if ($legacyReport.schema -ne 1 -or $legacyReport.status -ne 'complete' `
            -or $legacyReport.progressive -or $legacyReport.occt_version -ne '7.9.3' `
            -or $null -eq $legacyReport.ready_ms -or $legacyReport.ready_ms -lt 0) {
            throw 'The legacy loading control did not complete successfully.'
        }
        # An independent, geometry-free top-level PRODUCT_DEFINITION_SHAPE
        # must not make the geometric assembly lose first-open previews.
        # Keep this regression fixture separate from the unchanged v3 benchmark.
        $emptyRootCache = Join-Path $output 'gui-preview-cache-empty-root'
        if (Test-Path $emptyRootCache) { throw 'Empty-root verification requires a fresh preview cache.' }
        New-Item $emptyRootCache -ItemType Directory | Out-Null
        $emptyRootPath = Join-Path $guiEvidence 'empty-root-cold.json'
        try {
            $env:MAYO_PREVIEW_CACHE_DIR = $emptyRootCache
            Invoke-GuiLogged (Join-Path $bin 'mayo.exe') @('--loading-report', $emptyRootPath,
                '--quit-after-load', $emptyRootSample) (Join-Path $guiEvidence 'empty-root-cold.log')
        }
        finally { $env:MAYO_PREVIEW_CACHE_DIR = $cacheDirectory }
        $emptyRootReport = Read-VerifiedLoadingReport $emptyRootPath $emptyRootFixture.instances $false $emptyRootFixture.products
        Assert-VerifiedPreviewConcurrency $emptyRootReport $false
        Assert-OptimizedLoadingStages $emptyRootReport
        Assert-StreamingPreviewCache $emptyRootReport $false
        Assert-PreviewDiagnosticEvents $emptyRootPath $emptyRootFixture.emptyProductEntity -SaveEvidence
        # A deliberately loose guard against artificial scheduler delays. It
        # allows substantial progressive overhead and normal runner variation.
        $readyLimit = [Math]::Max(4.0 * [double]$legacyReport.ready_ms,
            [double]$legacyReport.ready_ms + 1500.0)
        $parallelReadyLimit = [Math]::Max(1.5 * [double]$serialReport.ready_ms,
            [double]$serialReport.ready_ms + 500.0)
        $parallelReadyRatio = [double]$coldReport.ready_ms / [double]$serialReport.ready_ms
        $timings = @()
        foreach ($entry in @(
            @{ Name = 'cold'; Report = $coldReport },
            @{ Name = 'warm'; Report = $warmReport },
            @{ Name = 'serial'; Report = $serialReport },
            @{ Name = 'legacy'; Report = $legacyReport },
            @{ Name = 'empty-root-cold'; Report = $emptyRootReport }
        )) {
            $report = $entry.Report
            if ($null -eq $report.process_cpu_ms -or $report.process_cpu_ms -lt 0 `
                -or $null -eq $report.total_ms -or $report.total_ms -le 0) {
                throw "Invalid process CPU/wall measurements: $($entry.Name)"
            }
            $cpuCores = [double]$report.process_cpu_ms / [double]$report.total_ms
            $timings += [pscustomobject]@{
                mode = $entry.Name; first_frame_ms = $report.first_frame_ms
                geometry_complete_ms = $report.geometry_complete_ms
                geometry_total_products = $report.geometry_total_products
                geometry_completed_at_first_frame = $report.geometry_completed_at_first_frame
                first_frame_before_geometry_complete = $report.first_frame_before_geometry_complete
                conversion_preview_ms = $report.conversion_preview_ms
                first_frame_handoff_ms = $report.first_frame_handoff_ms
                preview_worker_count = $report.preview_worker_count
                preview_peak_active_jobs = $report.preview_peak_active_jobs
                preview_max_inflight_jobs = $report.preview_max_inflight_jobs
                preview_peak_inflight_jobs = $report.preview_peak_inflight_jobs
                preview_mesh_jobs = $report.preview_mesh_jobs
                preview_mesh_jobs_before_geometry_complete = $report.preview_mesh_jobs_before_geometry_complete
                preview_pipeline_wait_ms = $report.preview_pipeline_wait_ms
                process_cpu_ms = $report.process_cpu_ms
                average_cpu_core_equivalents = $cpuCores
                ready_ms = $report.ready_ms; total_ms = $report.total_ms
                worker_complete_ms = $report.worker_complete_ms
                document_ready_ms = $report.document_ready_ms
                exact_publication_ms = $report.exact_publication_ms
                presentation_complete_ms = $report.presentation_complete_ms
                final_presentation_ms = $report.final_presentation_ms
                final_frame_status = $report.final_frame_status
                final_frame_ms = $report.final_frame_ms
                full_frame_ready_ms = $report.full_frame_ready_ms
                bulk_final_mesh_ms = $report.bulk_final_mesh_ms
                cache_snapshot_ms = $report.cache_snapshot_ms
                cache_format_version = $report.cache_format_version
                cache_content_kind = $report.cache_content_kind
                cache_read_code = $report.cache_read_code
                cache_write_code = $report.cache_write_code
                cached_preview_products = $report.cached_preview_products
                cached_preview_instances = $report.cached_preview_instances
                cache_file_bytes = $report.cache_file_bytes
                cache_decoded_bytes = $report.cache_decoded_bytes
                cache_peak_queued_bytes = $report.cache_peak_queued_bytes
                cache_peak_packet_bytes = $report.cache_peak_packet_bytes
                cache_queue_wait_ms = $report.cache_queue_wait_ms
                cache_writer_lifetime_ms = $report.cache_writer_lifetime_ms
                cache_checksum_ms = $report.cache_checksum_ms
                cache_validation_ms = $report.cache_validation_ms
                cache_decode_ms = $report.cache_decode_ms
                cache_publish_ms = $report.cache_publish_ms
                cache_read_ms = $report.cache_read_ms
                cache_write_ms = $report.cache_write_ms
                progressive_redraws = $report.progressive_redraws
                final_progressive_redraws = $report.final_progressive_redraws
                max_ui_batch_ms = $report.max_ui_batch_ms
                preview_queue_wait_ms = $report.preview_queue_wait_ms
                peak_memory_mib = [double]$report.process_peak_memory_bytes / 1MB
            }
            Write-Host ('GUI {0}: first frame {1:N2} ms; ready {2:N2} ms; worker {3:N2} ms; max UI batch {4:N2} ms; queue wait {5:N2} ms; peak memory {6:N1} MiB' -f `
                $entry.Name, $report.first_frame_ms, $report.ready_ms, $report.worker_complete_ms,
                $report.max_ui_batch_ms, $report.preview_queue_wait_ms, ([double]$report.process_peak_memory_bytes / 1MB))
            Write-Host ('GUI {0} CPU/parallelism: CPU {1:N2} ms; wall {2:N2} ms; average cores {3:N2}; preview workers {4}; peak computing {5}; peak inflight {6}/{7}; mesh jobs {8}; starts before geometry complete {9}; pipeline wait {10:N2} ms.' -f `
                $entry.Name, $report.process_cpu_ms, $report.total_ms, $cpuCores,
                $report.preview_worker_count, $report.preview_peak_active_jobs,
                $report.preview_peak_inflight_jobs, $report.preview_max_inflight_jobs,
                $report.preview_mesh_jobs, $report.preview_mesh_jobs_before_geometry_complete, $report.preview_pipeline_wait_ms)
        }
        Write-Host ('Cold first-open geometry gate: actual first frame {0:N2} ms; geometry complete {1:N2} ms; converted products at first frame {2}/{3}.' -f `
            $coldReport.first_frame_ms, $coldReport.geometry_complete_ms,
            $coldReport.geometry_completed_at_first_frame, $coldReport.geometry_total_products)
        Write-Host ('Scheduler regression limit for each progressive run: {0:N2} ms = max(4 * legacy ready, legacy ready + 1500 ms).' -f $readyLimit)
        Write-Host ('Default workers / synchronous ready ratio: {0:N3}; default ready limit {1:N2} ms = max(1.5 * serial ready, serial ready + 500 ms).' -f `
            $parallelReadyRatio, $parallelReadyLimit)
        @{
            commit = $commit; tag = $ReleaseTag; results = $timings
            scheduler_ready_limit_ms = $readyLimit
            guard = 'ready <= max(4 * legacy.ready_ms, legacy.ready_ms + 1500 ms)'
            parallel_ready_limit_ms = $parallelReadyLimit
            parallel_to_serial_ready_ratio = $parallelReadyRatio
            parallel_guard = 'cold.ready_ms <= max(1.5 * serial.ready_ms, serial.ready_ms + 500 ms)'
            runner_logical_processors = [int]$env:NUMBER_OF_PROCESSORS
        } | ConvertTo-Json -Depth 4 | Set-Content (Join-Path $guiEvidence 'timing-summary.json') -Encoding utf8
        foreach ($entry in @(@{ Name = 'cold'; Report = $coldReport }, @{ Name = 'warm'; Report = $warmReport },
            @{ Name = 'serial'; Report = $serialReport })) {
            if ([double]$entry.Report.ready_ms -gt $readyLimit) {
                throw "GUI $($entry.Name) loading exceeded the loose same-run scheduler regression limit ($($entry.Report.ready_ms) ms > $readyLimit ms)."
            }
        }
        if ([double]$coldReport.ready_ms -gt $parallelReadyLimit) {
            throw "Default preview workers exceeded the same-run synchronous control limit ($($coldReport.ready_ms) ms > $parallelReadyLimit ms)."
        }
        $previousReleaseComparison = Invoke-PreviousReleaseComparison $BaselineDirectory $progressiveSample $fixture $guiEvidence
        $v5ReleaseComparison = Invoke-PreviousReleaseComparison $V5BaselineDirectory $progressiveSample $fixture $guiEvidence 'v0.11.0-progressive.5'
        @{
            commit = $commit; tag = $ReleaseTag; fixture = $fixture
            cold = $coldReport; warm = $warmReport; serial = $serialReport; legacy = $legacyReport
            empty_root_fixture = $emptyRootFixture; empty_root_cold = $emptyRootReport
            empty_root_geometry_progress_passed = $true
            cold_geometry_progress_passed = $true
            preview_concurrency_passed = $true; parallel_guard_passed = $true
            parallel_ready_limit_ms = $parallelReadyLimit
            parallel_to_serial_ready_ratio = $parallelReadyRatio
            scheduler_guard_passed = $true; scheduler_ready_limit_ms = $readyLimit
            previous_release_comparison = $previousReleaseComparison
            v5_release_comparison = $v5ReleaseComparison
            streaming_cache_format = 2; streaming_cache_gate_passed = $true
            immediate_frame_events_passed = $true; import_stage_events_passed = $true
            final_mesh_event_pairs_passed = $true
            graphics_test_driver = 'Mesa 26.1.7 (CI only, excluded from portable package)'
        } | ConvertTo-Json -Depth 8 | Set-Content (Join-Path $evidence 'gui-progressive-passed.json') -Encoding utf8
        @{
            commit = $commit; tag = $ReleaseTag; occt = '7.9.3'; qt = '5.15.2'
            ctest_passed = $actual.Count; ctest_names = $actual
            inspected_samples = $kinds; presentation_states_per_sample = 5
            full_brep_bytes_unchanged = $true; graphics_dimensions = @(80, 60, 40)
            graphics_test_driver = 'Mesa 26.1.7 (CI only, excluded from portable package)'
        } | ConvertTo-Json | Set-Content (Join-Path $evidence 'regression-passed.json') -Encoding utf8
    }
    finally {
        foreach ($entry in $overlaid) {
            $destination = Join-Path $bin $entry.Name
            if ($entry.Existed) { Copy-Item (Join-Path $backup $entry.Name) $destination -Force }
            else { Remove-Item $destination -Force -ErrorAction SilentlyContinue }
        }
        foreach ($key in $savedEnvironment.Keys) {
            [Environment]::SetEnvironmentVariable($key, $savedEnvironment[$key], 'Process')
        }
        Get-ChildItem $build -Filter 'test-*-results.txt' -File | Copy-Item -Destination $evidence
        foreach ($name in @('progressive', 'progressive-loading', 'view-navigation')) {
            $progressiveOutput = Join-Path $build "tests/outputs/$name"
            if (Test-Path $progressiveOutput) { Copy-Item $progressiveOutput $evidence -Recurse -Force }
        }
        $lastTest = Join-Path $build 'Testing/Temporary/LastTest.log'
        if (Test-Path $lastTest) { Copy-Item $lastTest $evidence }
        Remove-Item $backup -Recurse -Force
    }
    return
}

$regressionPath = Join-Path $evidence 'regression-passed.json'
if (!(Test-Path $regressionPath)) { throw 'Run the Test phase successfully before packaging.' }
$regression = Get-Content $regressionPath -Raw | ConvertFrom-Json
if ($regression.commit -ne $commit -or $regression.tag -ne $ReleaseTag `
    -or $regression.ctest_passed -ne @($regression.ctest_names).Count `
    -or @($requiredTests | Where-Object { $_ -notin $regression.ctest_names }).Count -ne 0) {
    throw 'Regression evidence does not match this source revision and release tag.'
}
$measurementProof = Get-Content (Join-Path $evidence 'measurement-summary-passed.json') -Raw | ConvertFrom-Json
if (!$measurementProof.passed -or $measurementProof.commit -ne $commit -or $measurementProof.tag -ne $ReleaseTag `
    -or $measurementProof.test -ne 'test_measure_windows_interaction.ps1') { throw 'Local measurement helper regression evidence is missing or stale.' }
$guiProofPath = Join-Path $evidence 'gui-progressive-passed.json'
if (!(Test-Path $guiProofPath)) { throw 'The actual GUI cold/warm loading checks did not pass.' }
$guiProof = Get-Content $guiProofPath -Raw | ConvertFrom-Json
if ($guiProof.commit -ne $commit -or $guiProof.tag -ne $ReleaseTag -or $guiProof.fixture.instances -ne 512 `
    -or !$guiProof.cold_geometry_progress_passed -or !$guiProof.scheduler_guard_passed `
    -or !$guiProof.preview_concurrency_passed -or !$guiProof.parallel_guard_passed `
    -or !$guiProof.empty_root_geometry_progress_passed `
    -or !$guiProof.streaming_cache_gate_passed -or $guiProof.streaming_cache_format -ne 2 `
    -or !$guiProof.immediate_frame_events_passed -or !$guiProof.import_stage_events_passed `
    -or !$guiProof.final_mesh_event_pairs_passed `
    -or $guiProof.empty_root_fixture.file -ne 'nested-512-empty-root.step' `
    -or $guiProof.empty_root_fixture.roots -ne 2 -or $guiProof.empty_root_fixture.geometryRoots -ne 1 `
    -or $guiProof.empty_root_fixture.emptyRoots -ne 1 -or $guiProof.empty_root_fixture.products -ne 64 `
    -or $guiProof.empty_root_fixture.instances -ne 512 -or $guiProof.empty_root_fixture.emptyProductEntity -le 0) {
    throw 'GUI evidence does not match this source revision and release tag.'
}
$coldReport = Read-VerifiedLoadingReport (Join-Path $evidence 'progressive-gui/cold.json') 512 $false 64
$warmReport = Read-VerifiedLoadingReport (Join-Path $evidence 'progressive-gui/warm.json') 512 $true 64
$serialReport = Read-VerifiedLoadingReport (Join-Path $evidence 'progressive-gui/serial.json') 512 $false 64
$emptyRootReport = Read-VerifiedLoadingReport (Join-Path $evidence 'progressive-gui/empty-root-cold.json') 512 $false 64
foreach ($report in @($coldReport, $warmReport, $serialReport, $emptyRootReport)) {
    Assert-OptimizedLoadingStages $report
    Assert-StreamingPreviewCache $report ([bool]$report.preview_cache_hit)
}
Assert-VerifiedPreviewConcurrency $coldReport $false
Assert-VerifiedPreviewConcurrency $serialReport $true
Assert-VerifiedPreviewConcurrency $emptyRootReport $false
foreach ($mode in @('cold', 'warm', 'serial')) {
    Assert-PreviewDiagnosticEvents (Join-Path $evidence "progressive-gui/$mode.json")
}
Assert-PreviewDiagnosticEvents (Join-Path $evidence 'progressive-gui/empty-root-cold.json') $guiProof.empty_root_fixture.emptyProductEntity
for ($round = 1; $round -le 5; ++$round) {
    Assert-PreviewDiagnosticEvents (Join-Path $evidence "progressive-gui/previous-release-comparison/current-$round.json")
    Assert-PreviewDiagnosticEvents (Join-Path $evidence "progressive-gui/v5-release-comparison/current-$round.json")
}
Assert-PreviousReleaseComparison $guiProof.previous_release_comparison
Assert-PreviousReleaseComparison $guiProof.v5_release_comparison 'v0.11.0-progressive.5'
if ($coldReport.ready_ms -gt [Math]::Max(1.5 * [double]$serialReport.ready_ms, [double]$serialReport.ready_ms + 500.0)) {
    throw 'The parallel/synchronous timing comparison did not pass.'
}

$packageName = "mayo-$ReleaseTag-windows-x64-portable"
$stage = Join-Path $output $packageName
if (Test-Path $stage) { throw "Stage already exists; use a fresh output directory: $stage" }
New-Item $stage -ItemType Directory | Out-Null
foreach ($name in @('mayo.exe', 'mayo-conv.exe')) { Copy-Item (Join-Path $bin $name) $stage }
Get-Content (Join-Path $source 'scripts/measure-windows-interaction.ps1') -Raw |
    Set-Content (Join-Path $stage 'Measure-Mayo.ps1') -Encoding utf8BOM
Get-ChildItem $bin -Filter '*.dll' -File | Where-Object Name -NotLike 'Qt5Test*' | Copy-Item -Destination $stage
if (Test-Path (Join-Path $stage 'opengl32.dll')) { throw 'The portable package must not contain the CI Mesa OpenGL driver.' }

# Qt's deployment tool also follows plugin dependencies; do not rely solely on
# target DLL copying. The end-user package uses the installed graphics driver.
Invoke-Logged (Join-Path $QtRoot 'bin/windeployqt.exe') @('--release', '--no-opengl-sw', '--no-translations',
    '--no-compiler-runtime', '--dir', $stage, (Join-Path $stage 'mayo.exe'), (Join-Path $stage 'mayo-conv.exe')) `
    (Join-Path $evidence 'windeployqt.log')
foreach ($plugin in @('platforms/qwindows.dll', 'iconengines/qsvgicon.dll', 'imageformats/qsvg.dll')) {
    if (!(Test-Path (Join-Path $stage $plugin))) { throw "Qt deployment omitted $plugin." }
}
"[Paths]`nPrefix=.`nPlugins=.`n" | Set-Content (Join-Path $stage 'qt.conf') -Encoding ascii

$crtDirectories = @(Get-ChildItem (Join-Path $env:VCToolsRedistDir 'x64') -Directory -Filter 'Microsoft.VC*.CRT')
if ($crtDirectories.Count -ne 1) { throw 'Cannot identify the x64 MSVC redistributable CRT directory.' }
Get-ChildItem $crtDirectories[0].FullName -Filter '*.dll' -File | Copy-Item -Destination $stage -Force

$stageResources = Join-Path $stage 'resources'
New-Item $stageResources -ItemType Directory | Out-Null
# Only runtime resources, not the hundreds of source directories in OCCT's src/.
$resourceFolders = @($resourceMap.Values | ForEach-Object { ($_ -split '/')[0] } | Sort-Object -Unique)
foreach ($folder in $resourceFolders) { Copy-Item (Join-Path $resources $folder) $stageResources -Recurse }
$config = @('CSF_LANGUAGE=us', 'CSF_EXCEPTION_PROMPT=1')
foreach ($key in $resourceMap.Keys) { $config += "$key=resources/$($resourceMap[$key])" }
$config | Set-Content (Join-Path $stage 'opencascade.conf') -Encoding ascii
@'
@echo off
cd /d "%~dp0"
start "" "%~dp0mayo.exe" %*
'@ | Set-Content (Join-Path $stage 'Start-Mayo.cmd') -Encoding ascii

$samples = Join-Path $stage 'samples'
New-Item $samples -ItemType Directory | Out-Null
foreach ($kind in $kinds) {
    Copy-Item (Join-Path $sampleDirectory "box-with-unbounded-$kind.step") $samples
    Copy-Item (Join-Path $sampleDirectory "box-with-bounded-$kind.step") $samples
    Copy-Item (Join-Path $sampleDirectory "box-with-unbounded-$kind.brep") $samples
}
Copy-Item $progressiveSampleDirectory (Join-Path $samples 'progressive') -Recurse

$licenses = Join-Path $stage 'licenses'
New-Item $licenses -ItemType Directory | Out-Null
Copy-Item (Join-Path $source 'LICENSE.txt') $stage
# Package the complete guide, not its repository-only compatibility link.
$loadingGuide = Get-Content (Join-Path $source 'doc/progressive_step_loading.md') -Raw
$loadingGuide.Replace('../.github/workflows/release_windows_progressive.yml',
    "https://github.com/$env:GITHUB_REPOSITORY/blob/$commit/.github/workflows/release_windows_progressive.yml") |
    Set-Content (Join-Path $stage 'PROGRESSIVE_LOADING.md') -Encoding utf8
Copy-Item (Join-Path $source 'doc/3rdparty_licenses.md') $licenses
function Copy-LicenseFiles([string]$Root, [string]$Destination) {
    foreach ($file in Get-ChildItem $Root -File -Recurse | Where-Object { $_.Name -match '^(LICENSE|LICENCE|COPYING|COPYRIGHT|NOTICE|OCCT_LGPL_EXCEPTION)([._-]|$)' }) {
        $relative = [IO.Path]::GetRelativePath($Root, $file.FullName)
        $target = Join-Path $Destination $relative
        New-Item (Split-Path $target) -ItemType Directory -Force | Out-Null
        Copy-Item $file.FullName $target
    }
}
Copy-LicenseFiles $OcctDistribution (Join-Path $licenses 'occt-distribution')
Copy-LicenseFiles $QtRoot (Join-Path $licenses 'qt-distribution')
# aqt binary archives can omit the top-level Qt license files. Include the exact
# Qt 5.15.2 license texts explicitly, alongside the notices embedded by windeployqt.
$qtLicenses = Join-Path $licenses 'qt-5.15.2'
New-Item $qtLicenses -ItemType Directory | Out-Null
foreach ($name in @('LICENSE.LGPL3', 'LICENSE.GPL3', 'LICENSE.FDL')) {
    Invoke-WebRequest "https://raw.githubusercontent.com/qt/qtbase/v5.15.2/$name" -OutFile (Join-Path $qtLicenses $name)
}
@"
Mayo source and build scripts: https://github.com/$env:GITHUB_REPOSITORY/tree/$commit
Mayo is distributed under BSD-2-Clause. See ../LICENSE.txt.
Qt 5.15.2: https://download.qt.io/archive/qt/5.15/5.15.2/single/
Open CASCADE 7.9.3: https://github.com/Open-Cascade-SAS/OCCT/tree/V7_9_3
OCCT binary distribution: $env:OCCT_URL
OCCT distribution SHA256: $env:OCCT_SHA256
MSVC runtime DLLs: Microsoft Visual C++ Redistributable, distributed with Visual Studio 2022.
Qt and OCCT are dynamically linked. Interface-compatible replacement DLLs may be used.
Bundled third-party copyright and license notices are preserved in this directory.
Mesa is used only by CI tests and is not part of the portable application.
Optional Assimp support is not included in this testing build.
"@ | Set-Content (Join-Path $licenses 'SOURCES.txt') -Encoding utf8

@"
Mayo $ReleaseTag — Windows x64 渐进加载版

构建：Mayo 0.11.0 / Qt 5.15.2 / OCCT 7.9.3 / MSVC Release
源码提交：$commit

1. 完整解压 ZIP 到可写目录，运行 Start-Mayo.cmd。不要只从压缩包打开 exe。
2. 用一份零件较多、能正常打开的装配 STEP 对照原版本。首次打开时，文件解析
   完成后，已经转换好的零件应在后续零件仍转换时陆续出现，无需等整份装配完成转换。
   文件解析与首个可显示零件仍需等待；单个复杂零件及无法安全拆分的结构仍有等待阶段。
   初显使用临时轻量网格；完整几何和文档就绪后，切换为用户设置的正常精度和完整属性。
   STEP 完成几何和属性转换、转换回调返回后，销毁原始 reader 及其持有的解析和转换
   临时数据，再进入最终网格化。文档继续持有已转换的几何和属性；其他格式生命周期保持原样。
   绝对精度的最终网格按完整拓扑分量顺序分批，各批复用整模型精度参数，批次结束后释放
   临时网格数据；自定义相对精度保留整模型路径。共享拓扑和过大的连通分量都不拆开。
   首个零件显示后，程序按 CPU 自动选择预览网格工作线程，最多 4 个；后续转换和
   网格计算可重叠，多余工作不会无限堆积。CPU 占用和速度改善仍取决于模型。
3. 加载过程中转动、缩放模型；观察画面是否响应，相机是否被后续零件反复拉回。
   检查取消、关闭当前文档以及再次打开模型；取消加载应关闭未完成的文档。
4. 加载完成后，比较零件数量、装配层级、实例位置、颜色、显隐、面/边拾取与测量。
   同一个零件在多个位置出现时，尤其注意其位置和实例颜色是否保持正确。
5. 记录首次出现零件、可交互和完全加载完成的时间，以及程序日志中的各阶段耗时。
   关闭模型再打开同一个文件，比较再次加载情况；具体计时和缓存状态以日志为准。
6. 打开 samples/box-with-unbounded-cylinder.step：应看到 80×60×40 的方块，
   不应有贯穿视口的长线。平面、圆锥复现也应如此；bounded 对照样例应保留有限面。
   检查着色、带边线、线框、模式切换与“适合窗口”，确认先前无限面修复没有退化。
7. 对完全加载成功的模型导出 STEP/BREP 并重新打开，检查装配、颜色和有限几何。
   显示修复不删除原始面；STEP writer 本身仍可能跳过无边界面。
8. 反馈时请提供模型文件大小/零件数量、CPU/内存/显卡、各阶段耗时和异常截图。
   可使用包内公开样例说明问题，不必上传保密工业模型。

本机真实模型采样（Windows PowerShell 5.1 / PowerShell 7）：
在包所在目录打开 PowerShell，使用同一台机器、同一显示器、同一窗口大小及显示模式。
先测纯加载，期间不要旋转/缩放；每轮自动使用独立空预览缓存，完成后自动退出：
.\Measure-Mayo.ps1 -ModelPath 'D:\models\assembly.step' -Mode LoadOnly -Runs 3 -BaselinePath 'D:\mayo-old\mayo.exe' -DisplayMode '着色+边线'
如需同时测再次打开，可加 -WarmReopen；每轮先测空缓存，再用该轮的缓存目录重开，
汇总分别保留 cold/warm。-BaselinePath 用于支持 --loading-report 的自定义版本；
官方 Mayo v0.10.0 不支持此参数，需要按单独的官方对照方法采样，不能当作 0ms 对照。
再采样真实操作（窗口保持打开，操作结束后关闭 Mayo 才生成本轮汇总）：
.\Measure-Mayo.ps1 -ModelPath 'D:\models\assembly.step' -Mode Interactive -DisplayMode '着色+边线'
加载时旋转、滚轮缩放并点导航立方体；完整就绪后重复旋转，点击至少 10 个不同零件，
观察模型树定位及高亮。脚本将报告每类真实事件的样本数、中位数、p95和最大耗时，
并区分输入事件数、实际完成的不同绘制帧及合并到同一帧的输入数。
模型直接从原路径读取；报告、日志与独立缓存仅保存在本机 Documents/MayoMeasurements，
不复制或上传原始 STEP。可用 -OutputDirectory 指定一个新的本地结果目录。
显示模式由 -DisplayMode 记录并由操作者保持一致，脚本不自动更改程序显示设置。
旧版（包括 progressive.3）没有交互trace时，结果标记为不可用，不以 0ms代替；
只有双方同口径的实测数据才能比较旋转或点选延迟，不从单侧数据推断提速比例。
程序记录的边界为 Qt 输入handler开始到 OCCT redraw完成、树逻辑同步完成，或树viewport
Paint事件处理后的回调；这些数值不包含操作系统输入投递与显示器实际呈现延迟。
未命中模型树行或没有对应绘制完成事件的输入保留为未匹配，不计作成功或 0ms。
手动操作期间的加载耗时只作观察；新旧加载百分比仅在 LoadOnly 模式生成。

samples/progressive/nested-512.step 是公开合成装配：1 个根装配、64 种零件、512 个实例。
samples/progressive/nested-512-empty-root.step 在同一装配旁增加一个独立、没有几何的
顶层产品，用于验证空产品不会使整个装配退回等待完整转换的路径；几何零件仍为 64 种、512 实例。
可在命令行运行以下命令，退出时生成包含实际首帧、各阶段耗时及缓存状态的 JSON：
mayo.exe --loading-report first-open.json --quit-after-load samples\progressive\nested-512.step
再次运行并更换报告文件名，可比较缓存复用情况。计时不保证对所有工业模型同比例改善。
加载期间立即更新 first-open.json.events.jsonl，其中每行记录一个事件及已用时间。
未指定 --loading-report 时，应用数据目录中的 loading-reports 会为每次加载生成独立的
loading-UTCtimestamp-pid-docid.events.jsonl（UTC 时间、进程号、文档号）诊断文件，
并发打开多个文件不会相互覆盖；最终报告的 diagnostic_log 字段指向本次诊断文件的实际路径。
若结构需要回退完整转换，会记录 [STEP preview fallback]、原因及相关的实际 STEP #实体编号，
整体条件会单独标记；
忽略独立空顶层产品时记录 [STEP preview skipped empty root]。此文件逐条刷新，
无需等完整模型加载结束即可用来诊断为何仍未出现预览。

verification 目录记录本次全部 $($regression.ctest_passed) 个 CTest 的结果、三种无限面
复现的五种显示状态截图、包围盒和显示前后 BREP 字节一致性。
progressive-gui 记录实际 mayo.exe 对合成装配的首次/再次加载：均完成 512 个实例。
首次打开未命中缓存，实际首帧发生在几何转换完成之前，且首帧时完成转换的零件数
少于总数；报告字段为 first_frame_before_geometry_complete、geometry_complete_ms、
geometry_total_products 和 geometry_completed_at_first_frame。仅在网格化结束前显示不算通过。
均在后台任务完成前捕获实际预览首帧，首次保存预览缓存、再次命中缓存。
缓存为格式 v2 的流式临时预览；验证保存/命中原因码、64 种产品和 512 个实例，
以及文件、解码内存、队列和单个数据包的独立预算。热命中后仍读取、转换完整 STEP，
缓存不作为编辑、选择或测量的完整几何来源。缓存数据保存在本机，不随测量日志上传。
serial.json 使用独立空缓存和 MAYO_PREVIEW_WORKERS=0，记录关闭预览并发后的同步对照，
也必须在全部几何转换完成前显示首帧，并最终完成 512 个实例。
empty-root-cold.json 使用另一个独立空缓存验证带空顶层产品的 STEP，同样必须在
64 种几何零件全部转换完成前显示首帧，并通过最终 512 实例、默认并发和阶段时序检查。
其 events.jsonl 还必须记录实际被忽略的 STEP #产品编号，且不得回退；普通样例的
即时诊断则不得出现跳过空根或回退。使用公开样例的这些即时诊断也保留在 verification 中。
默认配置超过 1 个网格工作线程时，自动验证要求实际计算重叠，而不只是创建了多个线程。
preview_peak_active_jobs 记录同时计算的峰值；preview_peak_inflight_jobs 受
preview_max_inflight_jobs 限制。preview_mesh_jobs 只计首个同步零件之后的任务，样例为 63 个。
legacy.json 记录关闭渐进加载后的完整加载对照；该模式不填充渐进显示的实例计数。
timing-summary.json 记录同次运行的耗时对照。自动检查使用宽松的调度回退上限：
每次渐进加载的就绪时间不超过 max(旧路径的 4 倍, 旧路径 + 1500 ms)。
默认并发就绪时间也不超过 max(同步预览的 1.5 倍, 同步预览 + 500 ms)。
previous-release-comparison 记录与已发布 progressive.3 的同机对比：双方先预热文件系统，
每次使用独立空预览缓存，交替执行 5 组。comparison-summary.json 同时保存全部原始报告、
首帧/完整就绪/CPU/内存的中位数和被校验的前版源码提交与 ZIP 校验值。
本版发布还要求完整就绪中位数至少较前版降低 10%，首帧中位数不超过
max(前版的 1.25 倍, 前版 + 50 ms)。所有比较运行均须在几何转换完成前显示首帧，
并最终完成 512 个实例。该门槛验证公开样例的实际优化，不代表所有工业模型的速度承诺。
v5-release-comparison 另保留与 progressive.5 的 5 组交替对照：完整就绪中位数不超过
max(v5 的 1.10 倍, v5 + 50 ms)，首帧不超过 max(v5 的 1.25 倍, v5 + 50 ms)。
这些是公开样例的回退容差；官方 Mayo v0.10.0 与自定义历史版本分别标识。
document_ready_ms 标记后台释放源文档所有权，exact_publication_ms 标记开始建立完整展示，
presentation_complete_ms 标记完整展示和树就绪；final_presentation_ms 是后二者的差。
ready_ms 仍必须晚于后台任务和完整展示两者完成，缓存写入不会被漏算成已经就绪。
ready_ms 不等待完整模型的最后一帧绘制；新增 final_frame_ms 记录实际完成的完整模型帧，
full_frame_ready_ms 为 ready_ms 与 final_frame_ms 的较大值。当前版自动退出必须观察到
该完整帧。旧版未记录这些字段时显示不可用，不拿旧版 ready_ms 与新版完整帧耗时相除。
bulk_final_mesh_ms、cache_snapshot_ms 分别记录最终网格计算与已有网格缓存快照准备。
bulk_final_mesh_ms 保留历史字段名，包含新分批路径的完整最终网格操作；不要再加上各批
嵌套计时。final_mesh_plans 保留各root调用的独立计划；面/边目标是分批预算而非RSS硬上限。
首帧、最终帧、import_stage_finished 和 final_mesh_* 会实时写入 events.jsonl。
每批记录当前/峰值内存和完成、取消、异常状态；缺少finish表示未完成，不补零耗时。
采样脚本的 loading-progress.json 在最终报告缺失时仍保留这些已观察事件；完整就绪仍为未知。
STEP reader 的析构现在发生在转换阶段末尾，因此其耗时计入 transfer_ms；比较各阶段
耗时时应与逐产品转换计时分开看，完整就绪时间仍覆盖这项必要工作。
progressive_redraws 记录加载调度发起的重绘，final_progressive_redraws 必须为 1，
表示完整展示建立过程中合并重复重绘；用户主动导航产生的画面更新不计入该数。
process_cpu_ms 与 total_ms 使用相同测量区间；两者之比表示平均 CPU 核当量，
例如 2.0 表示平均约两个逻辑 CPU 的工作量，不等于整机 CPU 使用百分比。
conversion_preview_ms 是网格计算时长的总和，并发时可能大于实际经过的时间。
这用于拦截额外等待，不保证渐进模式总耗时更短，也不保证工业模型取得相同表现。
CI 图形验证使用 Mesa；本便携包不含 Mesa opengl32.dll，使用机器的显卡驱动。
measurement-summary-regression.log 记录本机采样脚本的纯数据回归，验证缺失事件、
多输入合帧、冷暖汇总及旧版字段缺失时的处理，不启动或上传私有模型。
package-smoke-passed.json 记录在独立打包目录中执行的 CLI 系统信息与 STEP→BREP 检查。
真实工业模型的加载速度、显卡表现和交互体验仍需用上述步骤验证。

包内含 mayo-conv.exe 命令行转换器；未启用可选 Assimp 插件。
功能边界、设置项、缓存与诊断说明见 PROGRESSIVE_LOADING.md。
全部文件校验见 SHA256SUMS.txt；第三方许可和源码来源见 licenses 目录。
"@ | Set-Content (Join-Path $stage 'TESTING-zh-CN.txt') -Encoding utf8

@{
    tag = $ReleaseTag; commit = $commit; qt = '5.15.2'; occt = '7.9.3'
    occt_distribution_sha256 = $env:OCCT_SHA256; build_configuration = 'Release'; architecture = 'x64'
    workflow_run = "https://github.com/$env:GITHUB_REPOSITORY/actions/runs/$env:GITHUB_RUN_ID"
    assimp = $false; mesa_bundled = $false; ctest_count = $regression.ctest_passed
    feature = 'progressive-loading'; mesh_quality = 'configured final quality'
    conversion_preview_quality = 'temporary VeryCoarse detached mesh'
    final_mesh_absolute_strategy = 'sequential independent topology batches; unchanged whole-root parameters'
    final_mesh_relative_strategy = 'existing whole-root operation'
    final_mesh_face_budget = 2048
    final_mesh_edge_budget = 8192
    final_mesh_budget_is_process_memory_limit = $false
    live_loading_frame_and_stage_events = $true
    preview_worker_default = 'up to 4, reserve one core; single-core uses synchronous mode'
    interaction_trace_environment = 'MAYO_INTERACTION_TRACE_FILE'
    interaction_trace_schema = 1
    local_measurement_script = 'Measure-Mayo.ps1'
    local_measurement_summary_regression = 'test_measure_windows_interaction.ps1'
    local_measurement_warm_reopen = $true
    preview_cache_format = 2
    preview_cache_content = 'temporary conversion-preview; full STEP import remains required'
    ready_endpoint = 'worker plus exact presentation/tree completion'
    full_frame_endpoint = 'max(ready_ms, final_frame_ms); actual final frame required'
    comparison_baselines = @('v0.11.0-progressive.3', 'v0.11.0-progressive.5')
} | ConvertTo-Json | Set-Content (Join-Path $stage 'BUILD-INFO.json') -Encoding utf8

# Validate the actual package with no Qt/OCCT development directories on PATH,
# and no inherited CSF/CASROOT/plugin paths to conceal missing resources or DLLs.
$savedEnvironment = @{}
$keys = @('PATH', 'CASROOT', 'QT_PLUGIN_PATH', 'QT_QPA_PLATFORM_PLUGIN_PATH', 'QTDIR', 'QT_ROOT_DIR')
$keys += @(Get-ChildItem Env: | Where-Object Name -Like 'CSF_*' | ForEach-Object Name)
foreach ($key in ($keys | Sort-Object -Unique)) {
    $savedEnvironment[$key] = [Environment]::GetEnvironmentVariable($key, 'Process')
    [Environment]::SetEnvironmentVariable($key, $null, 'Process')
}
$env:PATH = "$stage;$env:SystemRoot/System32;$env:SystemRoot"
$smoke = Join-Path $evidence 'package-smoke'
New-Item $smoke -ItemType Directory | Out-Null
Push-Location $stage
try {
    Invoke-Logged (Join-Path $stage 'mayo-conv.exe') @('--system-info') (Join-Path $smoke 'system-info.txt')
    foreach ($kind in $kinds) {
        $brep = Join-Path $smoke "box-with-unbounded-$kind.brep"
        Invoke-Logged (Join-Path $stage 'mayo-conv.exe') @((Join-Path $samples "box-with-unbounded-$kind.step"),
            '--export', $brep, '--no-progress') (Join-Path $smoke "convert-$kind.log")
        if (!(Test-Path $brep) -or (Get-Item $brep).Length -eq 0) { throw "Packaged conversion failed: $kind" }
    }
    @{
        commit = $commit; tag = $ReleaseTag; isolated_runtime = $true; step_to_brep_samples = $kinds
        mesa_bundled = $false; gui_rendering_verified_by = 'CTest, CI inspector, and actual GUI cold/warm loading with Mesa'
    } | ConvertTo-Json | Set-Content (Join-Path $evidence 'package-smoke-passed.json') -Encoding utf8
}
finally {
    Pop-Location
    foreach ($key in $savedEnvironment.Keys) {
        [Environment]::SetEnvironmentVariable($key, $savedEnvironment[$key], 'Process')
    }
}

if (Get-ChildItem $stage -File -Recurse | Where-Object Name -In @('opengl32.dll', 'opengl32sw.dll')) {
    throw 'A software OpenGL driver leaked into the portable package.'
}
Copy-Item $evidence (Join-Path $stage 'verification') -Recurse
$checksums = @(Get-ChildItem $stage -File -Recurse | Sort-Object FullName | ForEach-Object {
    $relative = [IO.Path]::GetRelativePath($stage, $_.FullName).Replace('\', '/')
    "{0}  {1}" -f (Get-FileHash $_.FullName -Algorithm SHA256).Hash.ToLowerInvariant(), $relative
})
$checksums | Set-Content (Join-Path $stage 'SHA256SUMS.txt') -Encoding utf8
$assets = Join-Path $output 'assets'
New-Item $assets -ItemType Directory | Out-Null
Compress-Archive -Path $stage -DestinationPath (Join-Path $assets "$packageName.zip") -CompressionLevel Optimal
Compress-Archive -Path $evidence -DestinationPath (Join-Path $assets "mayo-$ReleaseTag-windows-verification.zip") -CompressionLevel Optimal
Get-ChildItem $assets -File -Filter '*.zip' | Sort-Object Name | ForEach-Object {
    "{0}  {1}" -f (Get-FileHash $_.FullName -Algorithm SHA256).Hash.ToLowerInvariant(), $_.Name
} | Set-Content (Join-Path $assets 'SHA256SUMS.txt') -Encoding utf8
Write-Host "Verified portable package and evidence are ready in $assets"
