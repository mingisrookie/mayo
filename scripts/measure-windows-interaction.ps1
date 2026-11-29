# SPDX-License-Identifier: BSD-2-Clause
# Local-only measurements of the user's own model. No file upload or network calls.
# Compatible with Windows PowerShell 5.1 and PowerShell 7.
# Add -WarmReopen for an immediate second process using the preceding cold run's
# preview cache. Cold/warm medians stay separate; warm samples require cache hits.
# Per-run STEP hotspots and actual redraw timings supplement input-to-frame latency.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$ModelPath,
    [string]$MayoPath = (Join-Path $PSScriptRoot 'mayo.exe'),
    [string]$BaselinePath,
    [ValidateSet('Interactive', 'LoadOnly')][string]$Mode = 'Interactive',
    [ValidateRange(1, 10)][int]$Runs = 1,
    [string]$DisplayMode = 'existing Mayo display settings; keep identical in both versions',
    [string]$OutputDirectory,
    [switch]$WarmReopen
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

function Get-TimingStatistics([double[]]$Values) {
    $sorted = @($Values | Sort-Object)
    if ($sorted.Count -eq 0) {
        return [pscustomobject]@{ samples = 0; median_ms = $null; p50_ms = $null; p95_ms = $null; max_ms = $null }
    }
    $median = Get-Median $sorted
    return [pscustomobject]@{
        samples = $sorted.Count; median_ms = $median; p50_ms = $median
        p95_ms = $sorted[[Math]::Max(0, [int][Math]::Ceiling(0.95 * $sorted.Count) - 1)]
        max_ms = $sorted[-1]
    }
}

function Get-JsonLines([string]$Path) {
    $events = New-Object 'System.Collections.Generic.List[object]'
    $invalid = 0
    if (Test-Path -LiteralPath $Path -PathType Leaf) {
        foreach ($line in [IO.File]::ReadLines($Path)) {
            if ([string]::IsNullOrWhiteSpace($line)) { continue }
            try { $events.Add(($line | ConvertFrom-Json)) }
            catch { ++$invalid }
        }
    }
    return [pscustomobject]@{ events = $events.ToArray(); invalid_lines = $invalid }
}

function Get-RedrawKey($Event) {
    if (!$Event.PSObject.Properties['document_id'] -or !$Event.PSObject.Properties['redraw_index']) { return $null }
    return '{0}:{1}' -f $Event.document_id, $Event.redraw_index
}

function Get-InteractionSummary([string]$TracePath) {
    $definitions = [pscustomobject]@{
        p50 = 'Arithmetic median: the middle sorted value, or the mean of the two middle values for an even sample count; median_ms and p50_ms are identical.'
        p95 = 'Nearest rank: sorted value at ceil(0.95 * sample_count), using one-based indexing.'
        interaction_samples = 'One measured endpoint per real input token. Several inputs may complete at the same frame.'
        redraw_samples = 'One actual OCCT redraw per document_id + redraw_index; repeated frame_rendered records do not multiply that redraw.'
    }
    if ($Mode -ne 'Interactive') {
        return [pscustomobject]@{
            status = 'not-requested'; groups = @(); invalid_lines = 0
            redraw_status = 'not-requested'; redraw_groups = @(); action_redraw_groups = @(); statistics_definitions = $definitions
        }
    }
    if (!(Test-Path -LiteralPath $TracePath)) {
        return [pscustomobject]@{
            status = 'not-supported-or-trace-unavailable'; groups = @(); invalid_lines = 0
            redraw_status = 'not-supported-or-trace-unavailable'; redraw_groups = @(); action_redraw_groups = @(); statistics_definitions = $definitions
            note = 'No interaction timings are substituted. Older releases, including progressive.3, do not support this trace.'
        }
    }
    $parsed = Get-JsonLines $TracePath
    $events = @($parsed.events | Where-Object { $null -ne $_ -and $_.PSObject.Properties['event'] })
    $endpoints = @('frame_rendered', 'tree_synchronized', 'tree_paint_processed', 'tree_paint_not_required')
    $navigationActions = @('rotate', 'zoom', 'zoom_window', 'pan', 'cube_rotate')
    $samples = @($events | Where-Object {
        $_.event -in $endpoints -and $_.PSObject.Properties['phase'] -and $_.PSObject.Properties['action'] -and
            $_.PSObject.Properties['latency_ms'] -and $null -ne $_.latency_ms -and $_.latency_ms -ge 0 -and
            (($_.event -eq 'frame_rendered' -and $_.action -in $navigationActions) -or
                ($_.event -ne 'frame_rendered' -and $_.PSObject.Properties['matched'] -and $_.matched))
    })
    $groups = @()
    foreach ($group in $samples | Group-Object -Property phase, action, event) {
        $first = $group.Group[0]
        $stats = Get-TimingStatistics @($group.Group | ForEach-Object { [double]$_.latency_ms })
        $groups += [pscustomobject]@{
            phase = $first.phase; action = $first.action; endpoint = $first.event
            samples = $stats.samples; median_ms = $stats.median_ms; p50_ms = $stats.p50_ms; p95_ms = $stats.p95_ms; max_ms = $stats.max_ms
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
            status = $(if ($matching.Count -gt 0) { 'measured' } else { 'not-measured' }); samples = $matching.Count
        }
    }

    # Standalone redraw records describe actual frames, including frames with no input.
    # Prefer them over the same metrics copied into several input endpoint records.
    $redraws = @{}
    foreach ($eventType in @('redraw_completed', 'frame_rendered')) {
        foreach ($event in $events | Where-Object { $_.event -eq $eventType }) {
            $key = Get-RedrawKey $event
            if ($null -eq $key -or $redraws.ContainsKey($key) -or !$event.PSObject.Properties['redraw_ms'] -or
                    $null -eq $event.redraw_ms -or $event.redraw_ms -lt 0 -or !$event.PSObject.Properties['phase']) { continue }
            $row = [ordered]@{
                document_id = $event.document_id; redraw_index = $event.redraw_index
                phase = $event.phase; redraw_ms = [double]$event.redraw_ms; source_event = $eventType
                view_backend = $null; computed_mode = $null; msaa_samples = $null; resolution_scale = $null; displayed_structures = $null
            }
            foreach ($name in @('view_backend', 'computed_mode', 'msaa_samples', 'resolution_scale', 'displayed_structures')) {
                if ($event.PSObject.Properties[$name]) { $row[$name] = $event.$name }
            }
            $redraws[$key] = [pscustomobject]$row
        }
    }
    $redrawGroups = @()
    foreach ($group in @($redraws.Values) | Group-Object -Property phase, view_backend, computed_mode, msaa_samples, resolution_scale) {
        $first = $group.Group[0]
        $stats = Get-TimingStatistics @($group.Group | ForEach-Object { $_.redraw_ms })
        $structures = @($group.Group | Where-Object { $null -ne $_.displayed_structures } | ForEach-Object { $_.displayed_structures } | Sort-Object)
        $redrawGroups += [pscustomobject]@{
            phase = $first.phase; view_backend = $first.view_backend; computed_mode = $first.computed_mode
            msaa_samples = $first.msaa_samples; resolution_scale = $first.resolution_scale
            frames = $stats.samples; median_ms = $stats.median_ms; p50_ms = $stats.p50_ms; p95_ms = $stats.p95_ms; max_ms = $stats.max_ms
            min_displayed_structures = $(if ($structures.Count -gt 0) { $structures[0] } else { $null })
            max_displayed_structures = $(if ($structures.Count -gt 0) { $structures[-1] } else { $null })
        }
    }
    $actionFrames = @{}
    foreach ($sample in $samples | Where-Object { $_.event -eq 'frame_rendered' }) {
        $frameKey = Get-RedrawKey $sample
        if ($null -eq $frameKey -or !$redraws.ContainsKey($frameKey)) { continue }
        $key = '{0}:{1}:{2}' -f $sample.phase, $sample.action, $frameKey
        if (!$actionFrames.ContainsKey($key)) {
            $frame = $redraws[$frameKey]
            $actionFrames[$key] = [pscustomobject]@{
                phase = $sample.phase; frame_phase = $frame.phase; action = $sample.action
                redraw_ms = $frame.redraw_ms; input_samples = 0; view_backend = $frame.view_backend
                computed_mode = $frame.computed_mode; msaa_samples = $frame.msaa_samples; resolution_scale = $frame.resolution_scale
            }
        }
        ++$actionFrames[$key].input_samples
    }
    $actionRedrawGroups = @()
    foreach ($group in @($actionFrames.Values) | Group-Object -Property phase, frame_phase, action, view_backend, computed_mode, msaa_samples, resolution_scale) {
        $first = $group.Group[0]
        $stats = Get-TimingStatistics @($group.Group | ForEach-Object { $_.redraw_ms })
        $actionRedrawGroups += [pscustomobject]@{
            phase = $first.phase; frame_phase = $first.frame_phase; action = $first.action; view_backend = $first.view_backend
            computed_mode = $first.computed_mode; msaa_samples = $first.msaa_samples; resolution_scale = $first.resolution_scale
            frames = $stats.samples; input_samples = ($group.Group | Measure-Object -Property input_samples -Sum).Sum
            median_ms = $stats.median_ms; p50_ms = $stats.p50_ms; p95_ms = $stats.p95_ms; max_ms = $stats.max_ms
        }
    }
    return [pscustomobject]@{
        status = $(if ($samples.Count -gt 0) { 'measured' } else { 'trace-present-without-measured-input' })
        groups = $groups; endpoint_coverage = $coverage; invalid_lines = $parsed.invalid_lines
        unobserved_frames = @($events | Where-Object event -eq 'frame_not_observed').Count
        unmatched_tree_events = @($events | Where-Object {
            $_.event -eq 'tree_synchronized' -and $_.PSObject.Properties['matched'] -and !$_.matched
        }).Count
        redraw_status = $(if ($redraws.Count -gt 0) { 'measured' } else { 'not-supported-or-redraw-metrics-unavailable' })
        redraw_groups = $redrawGroups; action_redraw_groups = $actionRedrawGroups
        redraw_frame_count = $redraws.Count
        redraw_fallback_frame_count = @($redraws.Values | Where-Object source_event -eq 'frame_rendered').Count
        graphics_devices = @($events | Where-Object { $_.PSObject.Properties['graphics_device'] } |
            Select-Object document_id, view_backend, graphics_device)
        statistics_definitions = $definitions
        boundary = 'Qt handler dispatch to OCCT redraw, tree logical synchronization, or queued-after-Qt-paint callback; not physical screen presentation.'
        redraw_boundary = 'Elapsed time inside the explicit OCCT Redraw/Update call. Input latency also includes queued work. Action groups deduplicate within each action; a frame shared by different actions can appear in both groups.'
        redraw_phase = 'Standalone redraw_completed supplies frame phase; fallback records use input phase because an independent frame phase is unavailable.'
    }
}

function Get-ImmediateLoadingSummary([object[]]$Events, $LoadingReport = $null) {
    $observations = @($Events | Where-Object {
        $null -ne $_ -and $_.PSObject.Properties['event'] -and $_.event -in @(
            'first_model_frame', 'final_model_frame', 'import_stage_finished', 'final_mesh_started',
            'final_mesh_finished', 'final_mesh_plan', 'final_mesh_batch_started', 'final_mesh_batch_finished')
    })
    $issues = New-Object 'System.Collections.Generic.List[string]'
    $isNonnegativeNumber = { param($value)
        ($value -is [int] -or $value -is [long] -or $value -is [double] -or $value -is [decimal]) `
            -and ![double]::IsNaN([double]$value) -and ![double]::IsInfinity([double]$value) -and $value -ge 0
    }
    $lastElapsed = -1.0
    foreach ($event in $observations) {
        if (!$event.PSObject.Properties['elapsed_ms'] -or !(& $isNonnegativeNumber $event.elapsed_ms)) {
            $issues.Add('An immediate loading event has no valid session elapsed_ms')
        }
        elseif ($event.elapsed_ms -lt $lastElapsed) { $issues.Add('Immediate loading event clock moved backwards') }
        else { $lastElapsed = [double]$event.elapsed_ms }
    }
    $firstEvents = @($observations | Where-Object event -eq 'first_model_frame')
    $finalEvents = @($observations | Where-Object event -eq 'final_model_frame')
    $first = $null; $final = $null; $firstMs = $null; $finalMs = $null
    if ($firstEvents.Count -gt 1) { $issues.Add('Duplicate first_model_frame events; no unique first-frame measurement selected') }
    elseif ($firstEvents.Count -eq 1) {
        $first = $firstEvents[0]
        if ($first.PSObject.Properties['first_frame_ms'] -and (& $isNonnegativeNumber $first.first_frame_ms)) {
            $firstMs = $first.first_frame_ms
            if ($first.PSObject.Properties['elapsed_ms'] -and $first.elapsed_ms -lt $firstMs) {
                $issues.Add('First-frame observation is later than its own emission timestamp')
            }
        }
        else { $issues.Add('Invalid immediate first_frame_ms') }
    }
    if ($finalEvents.Count -gt 1) { $issues.Add('Duplicate final_model_frame events; no unique final-frame measurement selected') }
    elseif ($finalEvents.Count -eq 1) {
        $final = $finalEvents[0]
        if ($final.PSObject.Properties['final_frame_ms'] -and (& $isNonnegativeNumber $final.final_frame_ms)) {
            $finalMs = $final.final_frame_ms
            if ($final.PSObject.Properties['elapsed_ms'] -and $final.elapsed_ms -lt $finalMs) {
                $issues.Add('Final-frame observation is later than its own emission timestamp')
            }
        }
        else { $issues.Add('Invalid immediate final_frame_ms') }
    }
    $pairs = New-Object 'System.Collections.Generic.List[object]'
    $openMesh = $null
    foreach ($event in $observations) {
        if ($event.event -eq 'final_mesh_started') {
            if (!$event.PSObject.Properties['mesh_call_index'] -or !(& $isNonnegativeNumber $event.mesh_call_index) `
                -or $event.mesh_call_index -le 0 -or [Math]::Floor($event.mesh_call_index) -ne $event.mesh_call_index) {
                $issues.Add('Final mesh start has no valid call index')
                continue
            }
            if ($null -ne $openMesh) { $issues.Add('Overlapping final mesh starts; preceding call has no matching finish') }
            $pair = [pscustomobject]@{
                mesh_call_index = $event.mesh_call_index
                started_elapsed_ms = $(if ($event.PSObject.Properties['elapsed_ms']) { $event.elapsed_ms } else { $null })
                finished_elapsed_ms = $null; duration_ms = $null; completed = $null; failed = $null; aborted = $null
                status = 'started-without-finish'
            }
            $pairs.Add($pair)
            $openMesh = $pair
        }
        elseif ($event.event -eq 'final_mesh_finished') {
            if ($null -eq $openMesh -or !$event.PSObject.Properties['mesh_call_index'] `
                -or !(& $isNonnegativeNumber $event.mesh_call_index) -or $event.mesh_call_index -le 0 `
                -or [Math]::Floor($event.mesh_call_index) -ne $event.mesh_call_index `
                -or $event.mesh_call_index -ne $openMesh.mesh_call_index) {
                $issues.Add('Final mesh finish has no matching start/call index')
                continue
            }
            $openMesh.finished_elapsed_ms = $(if ($event.PSObject.Properties['elapsed_ms']) { $event.elapsed_ms } else { $null })
            if ($event.PSObject.Properties['duration_ms'] -and (& $isNonnegativeNumber $event.duration_ms)) {
                $openMesh.duration_ms = $event.duration_ms
            }
            else { $issues.Add('Final mesh finish has no measured duration') }
            if ($event.PSObject.Properties['completed'] -and $event.completed -is [bool]) {
                $openMesh.completed = $event.completed
                $openMesh.status = $(if ($event.completed) { 'completed' } else { 'finished-without-success' })
            }
            else { $issues.Add('Final mesh finish has no completion state'); $openMesh.status = 'invalid-finish' }
            foreach ($flag in @('failed', 'aborted')) {
                if ($event.PSObject.Properties[$flag]) {
                    if ($event.$flag -is [bool]) { $openMesh.$flag = $event.$flag }
                    else { $issues.Add("Final mesh finish has an invalid $flag flag") }
                }
            }
            if ($openMesh.completed -eq $true -and ($openMesh.failed -eq $true -or $openMesh.aborted -eq $true)) {
                $issues.Add('Final mesh completion contradicts its failure/cancellation state')
            }
            $openMesh = $null
        }
    }
    $reportIssues = New-Object 'System.Collections.Generic.List[string]'
    if ($null -ne $LoadingReport) {
        foreach ($field in @('first_frame_ms', 'final_frame_ms')) {
            $observed = $(if ($field -eq 'first_frame_ms') { $firstMs } else { $finalMs })
            if ($null -ne $observed -and $LoadingReport.PSObject.Properties[$field] `
                -and $null -ne $LoadingReport.$field `
                -and (!(& $isNonnegativeNumber $LoadingReport.$field) `
                    -or [Math]::Abs([double]$observed - [double]$LoadingReport.$field) -gt 0.001)) {
                $reportIssues.Add("Immediate $field disagrees with the final loading report")
            }
        }
        if ($null -ne $first -and $first.PSObject.Properties['geometry_completed_at_first_frame'] `
            -and $LoadingReport.PSObject.Properties['geometry_completed_at_first_frame'] `
            -and $first.geometry_completed_at_first_frame -ne $LoadingReport.geometry_completed_at_first_frame) {
            $reportIssues.Add('Immediate first-frame geometry count disagrees with the final loading report')
        }
        if ($null -ne $final -and $final.PSObject.Properties['exact_instances'] `
            -and $LoadingReport.PSObject.Properties['exact_instances'] `
            -and $final.exact_instances -ne $LoadingReport.exact_instances) {
            $reportIssues.Add('Immediate final-frame instance count disagrees with the final loading report')
        }
    }
    $finished = @($pairs | Where-Object { $null -ne $_.finished_elapsed_ms -and $null -ne $_.duration_ms })
    return [pscustomobject]@{
        schema = 1; status = $(if ($observations.Count -eq 0) { 'not-supported-or-events-unavailable' }
            elseif ($issues.Count -gt 0) { 'observed-with-invalid-records' } else { 'observed' })
        event_count = $observations.Count; first_model_frame = $first; final_model_frame = $final
        first_frame_ms = $firstMs; final_frame_ms = $finalMs
        first_frame_source = $(if ($null -ne $firstMs) { 'immediate-first-model-frame-event' } else { 'unavailable' })
        import_stages = @($observations | Where-Object event -eq 'import_stage_finished')
        final_mesh_pairs = $pairs.ToArray()
        final_mesh_unfinished_calls = @($pairs | Where-Object status -eq 'started-without-finish').Count
        finished_final_mesh_duration_ms = $(if ($finished.Count -gt 0) { ($finished | Measure-Object -Property duration_ms -Sum).Sum } else { $null })
        final_mesh_plans = @($observations | Where-Object event -eq 'final_mesh_plan')
        final_mesh_batches = @($observations | Where-Object { $_.event -in @('final_mesh_batch_started', 'final_mesh_batch_finished') })
        report_consistency = $(if ($null -eq $LoadingReport) { 'report-unavailable' }
            elseif ($observations.Count -eq 0) { 'events-unavailable' }
            elseif ($reportIssues.Count -gt 0) { 'conflict' } else { 'available-fields-agree' })
        report_state_ready_ms = $(if ($null -ne $LoadingReport -and $LoadingReport.PSObject.Properties['ready_ms']) { $LoadingReport.ready_ms } else { $null })
        report_full_frame_ready_ms = $(if ($null -ne $LoadingReport -and $LoadingReport.PSObject.Properties['full_frame_ready_ms']) { $LoadingReport.full_frame_ready_ms } else { $null })
        event_issues = $issues.ToArray(); report_issues = $reportIssues.ToArray()
        boundary = 'Immediate frame payloads and stage events use the loading session clock. Emission elapsed_ms is not a replacement for observation time. No interaction/Qt/startup clock is mixed in.'
        incomplete_boundary = 'An observed first frame survives a missing final report. Unfinished final mesh calls have null duration/completion; neither ready nor full-frame readiness is inferred.'
    }
}

function Get-StepHotspotSummary([string]$DiagnosticPath, [string]$ProcessLogPath, $LoadingReport = $null) {
    $messages = New-Object 'System.Collections.Generic.List[object]'
    $invalid = 0
    $source = 'unavailable'
    $lastElapsed = $null
    $diagnosticEvents = @()
    if (Test-Path -LiteralPath $DiagnosticPath -PathType Leaf) {
        $parsed = Get-JsonLines $DiagnosticPath
        $invalid = $parsed.invalid_lines
        $diagnosticEvents = $parsed.events
        foreach ($event in $parsed.events) {
            if ($null -eq $event) { continue }
            if ($event.PSObject.Properties['elapsed_ms'] -and $null -ne $event.elapsed_ms) {
                $lastElapsed = [Math]::Max($(if ($null -eq $lastElapsed) { 0.0 } else { $lastElapsed }), [double]$event.elapsed_ms)
            }
            if ($event.PSObject.Properties['message'] -and $event.message -match '\[STEP (product (start|timing|operation)|assembly timing)\]') {
                $messages.Add([pscustomobject]@{
                    text = [string]$event.message
                    elapsed_ms = $(if ($event.PSObject.Properties['elapsed_ms']) { $event.elapsed_ms } else { $null })
                })
            }
        }
        if ($messages.Count -gt 0) { $source = 'loading-diagnostic-jsonl' }
    }
    if ($messages.Count -eq 0 -and (Test-Path -LiteralPath $ProcessLogPath -PathType Leaf)) {
        foreach ($line in [IO.File]::ReadLines($ProcessLogPath)) {
            if ($line -match '\[STEP (product (start|timing|operation)|assembly timing)\]') {
                $messages.Add([pscustomobject]@{ text = $line; elapsed_ms = $null })
            }
        }
        if ($messages.Count -gt 0) { $source = 'process-log-without-event-clock' }
    }
    $products = @{}
    $operations = New-Object 'System.Collections.Generic.List[object]'
    $assembly = New-Object 'System.Collections.Generic.List[object]'
    $unparsed = 0
    $number = '[0-9]+(?:\.[0-9]+)?'
    $invariant = [Globalization.CultureInfo]::InvariantCulture
    foreach ($message in $messages) {
        $text = $message.text
        if ($text -match ('\[STEP assembly timing\] final_document_transfer_ms=(?<ms>' + $number + '); roots=(?<roots>\d+)')) {
            $assembly.Add([pscustomobject]@{
                final_document_transfer_ms = [double]::Parse($Matches.ms, $invariant); roots = [int]$Matches.roots; elapsed_ms = $message.elapsed_ms
            })
            continue
        }
        if ($text -notmatch '\[STEP product (?<kind>start|timing|operation)\] STEP #(?<id>\d+);') { ++$unparsed; continue }
        $kind = $Matches.kind
        $id = [long]$Matches.id
        if (!$products.ContainsKey($id)) {
            $products[$id] = [pscustomobject]@{
                step_entity_id = $id; ordinal = $null; expected_products = $null; instances = $null
                start_elapsed_ms = $null; completed_elapsed_ms = $null; started = $false; completed = $false
                transfer_ms = $null; copy_ms = $null; publish_ms = $null; measured_work_ms = $null
                transfer_ok = $null; has_shape = $null; canceled = $null
                operations = (New-Object 'System.Collections.Generic.List[object]')
            }
        }
        $product = $products[$id]
        if ($kind -eq 'start' -and $text -match 'ordinal=(?<ordinal>\d+)/(?<total>\d+); instances=(?<instances>\d+)') {
            $product.ordinal = [int]$Matches.ordinal; $product.expected_products = [int]$Matches.total
            $product.instances = [long]$Matches.instances; $product.start_elapsed_ms = $message.elapsed_ms; $product.started = $true
        }
        elseif ($kind -eq 'timing' -and $text -match ('ordinal=(?<ordinal>\d+)/(?<total>\d+); transfer_ms=(?<transfer>' + $number +
                '); copy_ms=(?<copy>' + $number + '); publish_ms=(?<publish>' + $number + '); transfer_ok=(?<ok>true|false); has_shape=(?<shape>true|false); canceled=(?<canceled>true|false)')) {
            $product.ordinal = [int]$Matches.ordinal; $product.expected_products = [int]$Matches.total
            $product.transfer_ms = [double]::Parse($Matches.transfer, $invariant)
            $product.copy_ms = [double]::Parse($Matches.copy, $invariant)
            $product.publish_ms = [double]::Parse($Matches.publish, $invariant)
            $product.measured_work_ms = $product.transfer_ms + $product.copy_ms + $product.publish_ms
            $product.transfer_ok = $Matches.ok -eq 'true'; $product.has_shape = $Matches.shape -eq 'true'; $product.canceled = $Matches.canceled -eq 'true'
            $product.completed_elapsed_ms = $message.elapsed_ms; $product.completed = $true
        }
        elseif ($kind -eq 'operation' -and $text -match ('progress_scope=(?<scope>.*); observed_scope_ms=(?<ms>' + $number + '); attribution=last-named-progress-scope')) {
            $operation = [pscustomobject]@{
                step_entity_id = $id; ordinal = $product.ordinal; progress_scope = $Matches.scope
                observed_scope_ms = [double]::Parse($Matches.ms, $invariant)
            }
            $product.operations.Add($operation)
            $operations.Add($operation)
        }
        else { ++$unparsed }
    }
    $rows = @($products.Values | Where-Object { $_.started -or $_.completed -or $_.operations.Count -gt 0 } |
        Sort-Object ordinal, step_entity_id | ForEach-Object {
        [pscustomobject]@{
            step_entity_id = $_.step_entity_id; ordinal = $_.ordinal; expected_products = $_.expected_products; instances = $_.instances
            status = $(if ($_.completed) { 'completed' } elseif ($_.started) { 'started-without-completion' } else { 'partial-log-record' })
            started = $_.started; completed = $_.completed; start_elapsed_ms = $_.start_elapsed_ms; completed_elapsed_ms = $_.completed_elapsed_ms
            transfer_ms = $_.transfer_ms; copy_ms = $_.copy_ms; publish_ms = $_.publish_ms; measured_work_ms = $_.measured_work_ms
            observed_interval_ms = $(if ($null -ne $_.start_elapsed_ms -and $null -ne $_.completed_elapsed_ms) { $_.completed_elapsed_ms - $_.start_elapsed_ms } else { $null })
            incomplete_elapsed_lower_bound_ms = $(if (!$_.completed -and $null -ne $_.start_elapsed_ms -and $null -ne $lastElapsed) { [Math]::Max(0.0, $lastElapsed - $_.start_elapsed_ms) } else { $null })
            transfer_ok = $_.transfer_ok; has_shape = $_.has_shape; canceled = $_.canceled
            operations = $_.operations.ToArray()
        }
    })
    $completed = @($rows | Where-Object completed)
    $totals = [ordered]@{ completed_products = $completed.Count }
    foreach ($field in @('transfer_ms', 'copy_ms', 'publish_ms', 'measured_work_ms')) {
        $totals[$field] = $(if ($completed.Count -gt 0) { ($completed | Measure-Object -Property $field -Sum).Sum } else { $null })
    }
    $operationTotals = @($operations.ToArray() | Group-Object progress_scope | ForEach-Object {
        $measure = $_.Group | Measure-Object -Property observed_scope_ms -Sum -Maximum
        [pscustomobject]@{
            progress_scope = $_.Name; reported_product_intervals = $_.Count
            total_observed_scope_ms = $measure.Sum; max_observed_scope_ms = $measure.Maximum
        }
    } | Sort-Object total_observed_scope_ms -Descending)
    $expected = @($rows | Where-Object { $null -ne $_.expected_products } | ForEach-Object { $_.expected_products } | Sort-Object -Unique)
    return [pscustomobject]@{
        schema = 1; status = $(if ($rows.Count -gt 0) { 'measured' } elseif ($assembly.Count -gt 0) { 'assembly-timing-only' } else { 'not-supported-or-product-timings-unavailable' })
        source = $source; invalid_json_lines = $invalid; unparsed_timing_messages = $unparsed
        expected_product_counts = $expected; started_products = @($rows | Where-Object started).Count; completed_products = $completed.Count
        totals = [pscustomobject]$totals; products = $rows
        incomplete_products = @($rows | Where-Object { !$_.completed })
        top_transfer_products = @($completed | Sort-Object transfer_ms -Descending | Select-Object -First 20)
        top_copy_products = @($completed | Sort-Object copy_ms -Descending | Select-Object -First 20)
        top_publish_products = @($completed | Sort-Object publish_ms -Descending | Select-Object -First 20)
        operation_totals = $operationTotals; operations = $operations.ToArray(); final_assembly_transfers = $assembly.ToArray()
        loading_progress = Get-ImmediateLoadingSummary $diagnosticEvents $LoadingReport
        timing_boundary = 'Per-product wall time: transfer call, detached-copy construction, and synchronous publish callback. Publish can include meshing, backpressure or first-frame waits; these values are not CPU time or a complete import-stage decomposition.'
        operation_boundary = 'Only the largest up to three named progress-scope intervals per product are logged. Attribution follows the last named OCCT progress scope, not an exclusive function profiler. Aggregated scope times are partial observations, never proof of a specific function cost.'
        incomplete_boundary = 'A start without completion has no measured transfer duration. Its lower bound uses the last available diagnostic event, not the time this summary is generated.'
    }
}

function Get-PreviewCacheHit($LoadingReport) {
    if ($null -eq $LoadingReport) { return $null }
    if ($LoadingReport.PSObject.Properties['preview_cache_hit']) { return $LoadingReport.preview_cache_hit }
    if ($LoadingReport.PSObject.Properties['cache_hit']) { return $LoadingReport.cache_hit }
    return $null
}

function Get-LoadingMedians([object[]]$Results, [string]$Version, [string]$CachePhase) {
    $valid = @($Results | Where-Object {
        $_.version -eq $Version -and $_.cache_phase -eq $CachePhase -and $_.exit_code -eq 0 -and
            $null -ne $_.loading -and $_.loading.status -eq 'complete' -and
            ($CachePhase -eq 'cold' -or (Get-PreviewCacheHit $_.loading) -eq $true)
    })
    $metrics = @{ samples = $valid.Count }
    foreach ($field in @('first_frame_ms', 'ready_ms', 'final_frame_ms', 'full_frame_ready_ms', 'process_cpu_ms', 'process_peak_memory_bytes')) {
        $values = @($valid | Where-Object { $_.loading.PSObject.Properties[$field] -and $null -ne $_.loading.$field } |
            ForEach-Object { [double]$_.loading.$field })
        $metrics[$field] = Get-Median $values
    }
    return $metrics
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
    schema = 1; started_utc = [DateTime]::UtcNow.ToString('o'); mode = $Mode; rounds = $Runs; warm_reopen_requested = [bool]$WarmReopen
    model = @{ path = $model; bytes = $modelBefore.Length; last_write_utc = $modelBefore.LastWriteTimeUtc.ToString('o') }
    display_mode = $DisplayMode; display_mode_verification = 'User-declared; use the same monitor, window size and display mode in both versions.'
    hardware = $hardware; executables = $versions
    cache_policy = $(if ($WarmReopen) { 'Fresh independent preview cache per version and round; immediately reopen with that same cache in a separate process. OS filesystem cache is not cleared.' } else { 'Fresh independent preview cache for every run; OS filesystem cache is not cleared.' })
    p50_definition = 'Arithmetic median, averaging the two central values for even sample counts.'
    p95_definition = 'Nearest-rank percentile at ceil(0.95 * sample_count).'
    interaction_comparison = 'Only compare matching measured endpoints. Missing older-version traces are unavailable, never zero milliseconds.'
} | ConvertTo-Json -Depth 10 | Set-Content (Join-Path $output 'session.json') -Encoding UTF8

Write-Host "Results stay on this computer: $output"
Write-Host "Display mode recorded as: $DisplayMode"
Write-Host 'Keep the same monitor, window size, navigation style and display mode for every run.'
if ($WarmReopen) { Write-Host 'Each cold run will be followed by a separate warm reopen using exactly the same preview-cache directory. Warm medians require a confirmed cache hit.' }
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
        $coldId = "$($entry.label)-$round"
        $coldRunDir = Join-Path $output $coldId
        New-Item $coldRunDir -ItemType Directory | Out-Null
        $cache = Join-Path $coldRunDir 'preview-cache'
        New-Item $cache -ItemType Directory | Out-Null
        $phases = @('cold')
        if ($WarmReopen) { $phases += 'warm' }
        foreach ($cachePhase in $phases) {
            $id = $(if ($cachePhase -eq 'cold') { $coldId } else { "$coldId-warm" })
            $runDir = Join-Path $output $id
            if ($cachePhase -eq 'warm') { New-Item $runDir -ItemType Directory | Out-Null }
            $reportPath = Join-Path $runDir 'loading.json'
            $tracePath = Join-Path $runDir 'interaction.jsonl'
            $processLogPath = Join-Path $runDir 'process.log'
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
                        # A still-running writer may not have replaced its report yet.
                        # Preserve the process and retry rather than terminating the helper.
                        $liveLoad = $null
                        try { $liveLoad = Get-Content -LiteralPath $reportPath -Raw | ConvertFrom-Json } catch { }
                        if ($null -ne $liveLoad -and $liveLoad.PSObject.Properties['status'] -and $liveLoad.status -eq 'complete') {
                            Write-Host ('Complete model ready ({0:N2} ms). Now sample rotation and part-to-tree selection, then close Mayo.' -f $liveLoad.ready_ms)
                            $announcedReady = $true
                        }
                    }
                }
                $exitCode = $process.ExitCode
                ($stdout.GetAwaiter().GetResult() + [Environment]::NewLine + $stderr.GetAwaiter().GetResult()) |
                    Set-Content $processLogPath -Encoding UTF8
            }
            finally { $process.Dispose() }

            $load = $null
            $loadReportError = $null
            if (Test-Path -LiteralPath $reportPath) {
                try { $load = Get-Content -LiteralPath $reportPath -Raw | ConvertFrom-Json }
                catch { $loadReportError = $_.Exception.Message }
            }
            $interactions = Get-InteractionSummary $tracePath
            $diagnosticPath = $reportPath + '.events.jsonl'
            if ($null -ne $load -and $load.PSObject.Properties['diagnostic_log'] -and
                    ![string]::IsNullOrWhiteSpace($load.diagnostic_log) -and (Test-Path -LiteralPath $load.diagnostic_log)) {
                $diagnosticPath = $load.diagnostic_log
            }
            $hotspots = Get-StepHotspotSummary $diagnosticPath $processLogPath $load
            $hotspotPath = Join-Path $runDir 'step-hotspots.json'
            $hotspots | ConvertTo-Json -Depth 12 | Set-Content $hotspotPath -Encoding UTF8
            $hotspots.loading_progress | ConvertTo-Json -Depth 10 |
                Set-Content (Join-Path $runDir 'loading-progress.json') -Encoding UTF8
            if ($hotspots.products.Count -gt 0) {
                $hotspots.products | Select-Object -Property * -ExcludeProperty operations |
                    Export-Csv (Join-Path $runDir 'step-products.csv') -NoTypeInformation -Encoding UTF8
            }
            if ($hotspots.operations.Count -gt 0) {
                $hotspots.operations | Export-Csv (Join-Path $runDir 'step-operations.csv') -NoTypeInformation -Encoding UTF8
            }
            $cacheHit = Get-PreviewCacheHit $load
            $result = [pscustomobject]@{
                version = $entry.label; round = $round; exit_code = $exitCode; cache_phase = $cachePhase; cache_directory = $cache
                warm_reopen_status = $(if ($cachePhase -eq 'cold') { 'not-requested-for-this-run' } elseif ($cacheHit -eq $true) { 'confirmed-cache-hit' } elseif ($cacheHit -eq $false) { 'cache-miss' } else { 'cache-hit-not-reported' })
                loading = $load; loading_report_error = $loadReportError; interactions = $interactions
                loading_progress = $hotspots.loading_progress
                step_hotspots = [pscustomobject]@{
                    status = $hotspots.status; summary_file = $hotspotPath; completed_products = $hotspots.completed_products
                    incomplete_products = $hotspots.incomplete_products.Count; totals = $hotspots.totals
                }
            }
            $results += $result
            $result | ConvertTo-Json -Depth 14 | Set-Content (Join-Path $runDir 'summary.json') -Encoding UTF8
            if ($interactions.groups.Count -gt 0) {
                $interactions.groups | Export-Csv (Join-Path $runDir 'interaction-summary.csv') -NoTypeInformation -Encoding UTF8
                $interactions.groups | Format-Table phase, action, endpoint, samples, median_ms, p95_ms -AutoSize
            }
            elseif ($Mode -eq 'Interactive') {
                Write-Host "Interaction status: $($interactions.status). No missing timing is replaced with zero."
            }
            if ($interactions.redraw_groups.Count -gt 0) {
                $interactions.redraw_groups | Export-Csv (Join-Path $runDir 'redraw-summary.csv') -NoTypeInformation -Encoding UTF8
                $interactions.action_redraw_groups | Export-Csv (Join-Path $runDir 'action-redraw-summary.csv') -NoTypeInformation -Encoding UTF8
                Write-Host 'Actual OCCT redraw duration, deduplicated by frame (P50 is the arithmetic median):'
                $interactions.redraw_groups | Format-Table phase, view_backend, frames, p50_ms, p95_ms -AutoSize
            }
            if ($cachePhase -eq 'warm') {
                if ($cacheHit -eq $true -and $load.status -eq 'complete' -and $exitCode -eq 0) {
                    Write-Host ('Warm reopen cache hit; first frame {0:N2} ms; complete model {1:N2} ms.' -f $load.first_frame_ms, $load.ready_ms)
                }
                else { Write-Warning "Reopen $id did not complete with a reported cache hit; retained measurements are excluded from warm-cache medians." }
            }
            if ($null -eq $load -or $load.status -ne 'complete' -or $exitCode -ne 0) {
                if ($null -ne $hotspots.loading_progress.first_frame_ms) {
                    Write-Host ('Immediate model-frame event retained at {0:N2} ms; complete-state/full-frame readiness is not inferred.' -f `
                        $hotspots.loading_progress.first_frame_ms)
                }
                Write-Warning "Run $id did not complete successfully; retained evidence is excluded from loading medians."
            }
        }
    }
}

$modelAfter = Get-Item -LiteralPath $model
$sourceUnchanged = $modelBefore.Length -eq $modelAfter.Length -and $modelBefore.LastWriteTimeUtc -eq $modelAfter.LastWriteTimeUtc
$medians = @{}
$warmMedians = @{}
$reopenPairs = @()
foreach ($entry in $executables) {
    # Keep the existing loading_medians fields cold-only, including with WarmReopen.
    $medians[$entry.label] = Get-LoadingMedians $results $entry.label 'cold'
    if ($WarmReopen) { $warmMedians[$entry.label] = Get-LoadingMedians $results $entry.label 'warm' }
    foreach ($warm in @($results | Where-Object { $_.version -eq $entry.label -and $_.cache_phase -eq 'warm' })) {
        $cold = @($results | Where-Object { $_.version -eq $entry.label -and $_.round -eq $warm.round -and $_.cache_phase -eq 'cold' })[0]
        $reopenPairs += [pscustomobject]@{
            version = $entry.label; round = $warm.round; status = $warm.warm_reopen_status
            same_cache_directory = $cold.cache_directory -eq $warm.cache_directory
            cold_exit_code = $cold.exit_code; warm_exit_code = $warm.exit_code
            cold_status = $(if ($null -ne $cold.loading) { $cold.loading.status } else { 'report-unavailable' })
            warm_status = $(if ($null -ne $warm.loading) { $warm.loading.status } else { 'report-unavailable' })
            cold_first_frame_ms = $(if ($null -ne $cold.loading -and $cold.loading.PSObject.Properties['first_frame_ms']) { $cold.loading.first_frame_ms } else { $null })
            warm_first_frame_ms = $(if ($null -ne $warm.loading -and $warm.loading.PSObject.Properties['first_frame_ms']) { $warm.loading.first_frame_ms } else { $null })
            cold_ready_ms = $(if ($null -ne $cold.loading -and $cold.loading.PSObject.Properties['ready_ms']) { $cold.loading.ready_ms } else { $null })
            warm_ready_ms = $(if ($null -ne $warm.loading -and $warm.loading.PSObject.Properties['ready_ms']) { $warm.loading.ready_ms } else { $null })
        }
    }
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
    warm_reopen_requested = [bool]$WarmReopen; warm_loading_medians = $warmMedians; warm_reopen_pairs = $reopenPairs
    warm_median_admission = 'Only successful complete reopens with preview_cache_hit=true (or legacy cache_hit=true). Misses and unsupported cache-hit reports remain in results but are excluded.'
    p50_definition = 'Arithmetic median, averaging the two central values for even sample counts.'
    p95_definition = 'Nearest-rank percentile at ceil(0.95 * sample_count).'
    source_size_and_timestamp_unchanged = $sourceUnchanged; loading_comparison = $comparison
    interaction_comparison = 'Raw matching endpoint summaries only; no speedup percentage is inferred from absent or unmatched interaction samples.'
} | ConvertTo-Json -Depth 16 | Set-Content (Join-Path $output 'summary.json') -Encoding UTF8
Write-Host "Finished. Read $output\summary.json and each run's step-hotspots.json, interaction-summary.csv and redraw-summary.csv when available."
