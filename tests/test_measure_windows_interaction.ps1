# SPDX-License-Identifier: BSD-2-Clause
# Small, cross-platform regression tests for the local measurement summaries.
# This extracts only pure helper functions; it never launches Mayo or opens CAD.
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$source = Join-Path $PSScriptRoot '../scripts/measure-windows-interaction.ps1'
$tokens = $null
$errors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($source, [ref]$tokens, [ref]$errors)
if ($errors.Count -gt 0) { throw ($errors | Out-String) }
foreach ($function in $ast.FindAll({ param($node) $node -is [System.Management.Automation.Language.FunctionDefinitionAst] }, $true)) {
    Invoke-Expression $function.Extent.Text
}
$packageSource = Join-Path $PSScriptRoot '../scripts/package-windows-progressive.ps1'
$packageAst = [System.Management.Automation.Language.Parser]::ParseFile($packageSource, [ref]$tokens, [ref]$errors)
if ($errors.Count -gt 0) { throw ($errors | Out-String) }
$diagnosticGate = @($packageAst.FindAll({ param($node)
    $node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq 'Assert-PreviewDiagnosticEvents'
}, $true))
if ($diagnosticGate.Count -ne 1) { throw 'Missing release loading-event verification function.' }
Invoke-Expression $diagnosticGate[0].Extent.Text

function Assert-Equal($Actual, $Expected, [string]$Message) {
    if ($Actual -ne $Expected) { throw "$Message (actual=$Actual; expected=$Expected)" }
}
function Assert-Rejected([scriptblock]$Action, [string]$Message) {
    try { & $Action }
    catch { return }
    throw $Message
}

$temporary = Join-Path ([IO.Path]::GetTempPath()) ('mayo-measurement-test-' + [Guid]::NewGuid().ToString('N'))
New-Item $temporary -ItemType Directory | Out-Null
try {
    $Mode = 'Interactive'
    $trace = Join-Path $temporary 'interaction.jsonl'
    $absent = Get-InteractionSummary $trace
    Assert-Equal $absent.status 'not-supported-or-trace-unavailable' 'Missing trace must remain unavailable'
    Assert-Equal $absent.groups.Count 0 'Missing trace must not imply zero-latency samples'
    $stats = Get-TimingStatistics @(10.0, 20.0)
    Assert-Equal $stats.p50_ms 15.0 'Even P50 must be the arithmetic median'
    Assert-Equal $stats.median_ms $stats.p50_ms 'P50 must preserve the existing median definition'
    Assert-Equal $stats.p95_ms 20.0 'P95 must use nearest rank'
    Assert-Equal (Get-TimingStatistics @()).p50_ms $null 'Missing measurements must remain null'

    $events = @(@{ event = 'trace_started'; schema = 1 })
    foreach ($frame in @(
        @{ index = 1; ms = 8.0; phase = 'ready' },
        @{ index = 2; ms = 20.0; phase = 'ready' },
        @{ index = 3; ms = 5.0; phase = 'loading' }
    )) {
        $events += @{
            event = 'redraw_completed'; document_id = 7; redraw_index = $frame.index; redraw_ms = $frame.ms; phase = $frame.phase
            view_backend = 'synthetic'; computed_mode = $false; msaa_samples = 4; resolution_scale = 1.0; displayed_structures = 512
        }
    }
    foreach ($sample in @(
        @{ frame = 1; latency = 10 }, @{ frame = 1; latency = 20 },
        @{ frame = 1; latency = 30 }, @{ frame = 2; latency = 40 }
    )) {
        $events += @{
            event = 'frame_rendered'; phase = 'ready'; action = 'rotate'; latency_ms = $sample.latency
            document_id = 7; redraw_index = $sample.frame; redraw_ms = 999
        }
    }
    $events += @{ event = 'frame_rendered'; phase = 'ready'; action = 'view_click'; latency_ms = 0.01 }
    $events += @{ event = 'tree_synchronized'; phase = 'ready'; action = 'view_click'; latency_ms = 12; matched = $true }
    $events += @{ event = 'tree_synchronized'; phase = 'ready'; action = 'view_click'; latency_ms = 0.1; matched = $false }
    $events | ForEach-Object { $_ | ConvertTo-Json -Compress } | Set-Content $trace -Encoding UTF8
    Add-Content $trace 'invalid trailing line' -Encoding UTF8
    $summary = Get-InteractionSummary $trace
    $rotation = @($summary.groups | Where-Object action -eq 'rotate')[0]
    Assert-Equal $rotation.samples 4 'Input endpoint samples must not be deduplicated'
    Assert-Equal $rotation.p50_ms 25.0 'Input endpoint median must remain unchanged'
    Assert-Equal $summary.groups.Count 2 'Generic or unmatched clicks must not pollute endpoint groups'
    Assert-Equal $summary.unmatched_tree_events 1 'Unmatched tree clicks must remain visible'
    Assert-Equal $summary.invalid_lines 1 'Truncated JSONL records must be counted'
    Assert-Equal $summary.redraw_frame_count 3 'Actual redraws must be deduplicated'
    $readyRedraw = @($summary.redraw_groups | Where-Object phase -eq 'ready')[0]
    Assert-Equal $readyRedraw.frames 2 'Several input tokens must share one redraw sample'
    Assert-Equal $readyRedraw.p50_ms 14.0 'Redraw median must use actual frames, not weighted inputs or copied fallback fields'
    $actionRedraw = @($summary.action_redraw_groups | Where-Object action -eq 'rotate')[0]
    Assert-Equal $actionRedraw.frames 2 'Action redraws must also deduplicate frames'
    Assert-Equal $actionRedraw.input_samples 4 'Action redraw summary must retain input coverage'
    Assert-Equal $actionRedraw.p50_ms 14.0 'Action redraw median must not include idle loading frames'

    @{
        event = 'frame_rendered'; phase = 'ready'; action = 'rotate'; latency_ms = 50
        document_id = 7; redraw_index = 1; redraw_ms = 12
    } | ConvertTo-Json -Compress | Set-Content $trace -Encoding UTF8
    $fallback = Get-InteractionSummary $trace
    Assert-Equal $fallback.redraw_fallback_frame_count 1 'Intermediate trace formats must support identified frame fallback'
    @{ event = 'frame_rendered'; phase = 'ready'; action = 'rotate'; latency_ms = 50 } |
        ConvertTo-Json -Compress | Set-Content $trace -Encoding UTF8
    Assert-Equal (Get-InteractionSummary $trace).redraw_status 'not-supported-or-redraw-metrics-unavailable' 'Old traces must not fabricate redraw metrics'
    $Mode = 'LoadOnly'
    Assert-Equal (Get-InteractionSummary $trace).status 'not-requested' 'Load-only mode must not claim measured interaction'

    $diagnostics = Join-Path $temporary 'loading.json.events.jsonl'
    $processLog = Join-Path $temporary 'process.log'
    $messages = @(
        @{ elapsed_ms = 100; message = '[STEP product start] STEP #101; ordinal=1/3; instances=5' },
        @{ elapsed_ms = 175; message = '[STEP product timing] STEP #101; ordinal=1/3; transfer_ms=40.000; copy_ms=2.000; publish_ms=30.000; transfer_ok=true; has_shape=true; canceled=false' },
        @{ elapsed_ms = 176; message = '[STEP product operation] STEP #101; progress_scope=Fixing face; observed_scope_ms=25.000; attribution=last-named-progress-scope' },
        @{ elapsed_ms = 177; message = '[STEP product operation] STEP #101; progress_scope=Transfer; nested; observed_scope_ms=10.000; attribution=last-named-progress-scope' },
        @{ elapsed_ms = 200; message = '[STEP product start] STEP #102; ordinal=2/3; instances=4' },
        @{ elapsed_ms = 360; message = '[STEP product timing] STEP #102; ordinal=2/3; transfer_ms=150.000; copy_ms=4.000; publish_ms=1.000; transfer_ok=true; has_shape=true; canceled=false' },
        @{ elapsed_ms = 361; message = '[STEP product operation] STEP #102; progress_scope=Fixing face; observed_scope_ms=100.000; attribution=last-named-progress-scope' },
        @{ elapsed_ms = 400; message = '[STEP product start] STEP #103; ordinal=3/3; instances=1' },
        @{ elapsed_ms = 500; message = '[STEP assembly timing] final_document_transfer_ms=20.000; roots=1' }
    )
    $messages | ForEach-Object { $_ | ConvertTo-Json -Compress } | Set-Content $diagnostics -Encoding UTF8
    $hotspots = Get-StepHotspotSummary $diagnostics $processLog
    Assert-Equal $hotspots.status 'measured' 'Product logs must be recognized'
    Assert-Equal $hotspots.started_products 3 'Start records must retain expected work'
    Assert-Equal $hotspots.completed_products 2 'Incomplete products must not be counted as completed'
    Assert-Equal $hotspots.top_transfer_products[0].step_entity_id 102 'Hotspots must rank actual completed transfer duration'
    Assert-Equal $hotspots.totals.transfer_ms 190.0 'Transfer totals must use completed products only'
    Assert-Equal $hotspots.totals.measured_work_ms 227.0 'Transfer/copy/publish must remain distinct additive wall intervals'
    Assert-Equal $hotspots.incomplete_products[0].transfer_ms $null 'Missing completion must not imply zero transfer time'
    Assert-Equal $hotspots.incomplete_products[0].incomplete_elapsed_lower_bound_ms 100.0 'Incomplete lower bound must use recorded event time only'
    Assert-Equal $hotspots.operation_totals[0].total_observed_scope_ms 125.0 'Logged operation observations must aggregate accurately'
    Assert-Equal $hotspots.operations[1].progress_scope 'Transfer; nested' 'Scope names may contain semicolons'
    Assert-Equal $hotspots.final_assembly_transfers[0].final_document_transfer_ms 20.0 'Final document transfer must remain separately reported'
    # Exercise JSON serialization of arrays and nested operation records.
    $roundTrip = $hotspots | ConvertTo-Json -Depth 12 | ConvertFrom-Json
    Assert-Equal $roundTrip.products.Count 3 'Machine-readable hotspot JSON must retain every product'
    $messages[1].message | Set-Content $processLog -Encoding UTF8
    Remove-Item $diagnostics
    $fallbackHotspots = Get-StepHotspotSummary $diagnostics $processLog
    Assert-Equal $fallbackHotspots.source 'process-log-without-event-clock' 'Plain process-log fallback must be explicit'
    Assert-Equal $fallbackHotspots.products[0].start_elapsed_ms $null 'Plain process logs must not fabricate clock values'

    $eventReportPath = Join-Path $temporary 'immediate.json'
    $eventPath = "$eventReportPath.events.jsonl"
    $virtualModelPath = Join-Path $temporary 'not-opened.step'
    $eventReport = [pscustomobject]@{
        schema = 1; status = 'complete'; progressive = $true; file = $virtualModelPath; diagnostic_log = $eventPath
        total_ms = 84.0; first_frame_ms = 25.0; final_frame_ms = 81.0; final_frame_status = 'observed'
        ready_ms = 82.0; full_frame_ready_ms = 82.0; geometry_complete_ms = 40.0
        geometry_completed_at_first_frame = 1; geometry_total_products = 64; first_frame_before_geometry_complete = $true
        exact_instances = 512; preview_instances = 512; preview_cache_hit = $false
        read_ms = 10.0; transfer_ms = 34.0; mesh_ms = 30.0; bulk_final_mesh_ms = 24.0; final_mesh_calls = 1
    }
    $timeline = @(
        @{ event = 'load_started'; elapsed_ms = 0.0; file = $virtualModelPath },
        @{ event = 'import_stage_finished'; elapsed_ms = 11.0; stage = 'read'; duration_ms = 10.0 },
        @{ event = 'first_model_frame'; elapsed_ms = 25.1; first_frame_ms = 25.0
            geometry_completed_at_first_frame = 1; geometry_total_products = 64
            before_geometry_complete_at_observation = $true; preview_instances = 8; exact_instances = 0 },
        @{ event = 'import_stage_finished'; elapsed_ms = 45.0; stage = 'transfer'; duration_ms = 34.0 },
        @{ event = 'final_mesh_started'; elapsed_ms = 46.0; mesh_call_index = 1 },
        @{ event = 'final_mesh_plan'; elapsed_ms = 47.0; mesh_call_index = 1; strategy = 'whole-root-relative' },
        @{ event = 'final_mesh_finished'; elapsed_ms = 70.1; mesh_call_index = 1; duration_ms = 24.0
            completed = $true; failed = $false; aborted = $false },
        @{ event = 'import_stage_finished'; elapsed_ms = 76.0; stage = 'post_process'; duration_ms = 30.0 },
        @{ event = 'import_stage_finished'; elapsed_ms = 78.0; stage = 'publish'; duration_ms = 1.0 },
        @{ event = 'final_model_frame'; elapsed_ms = 81.1; final_frame_ms = 81.0; exact_instances = 512 }
    )
    $eventReport | ConvertTo-Json -Depth 8 | Set-Content $eventReportPath -Encoding UTF8
    $timeline | ForEach-Object { $_ | ConvertTo-Json -Compress } | Set-Content $eventPath -Encoding UTF8
    Assert-PreviewDiagnosticEvents $eventReportPath -SaveEvidence
    $verifiedEvents = Get-Content "$eventReportPath.events-verified.json" -Raw | ConvertFrom-Json
    Assert-Equal $verifiedEvents.passed $true 'Whole-root final mesh must pass the same event gate'
    Assert-Equal $verifiedEvents.final_mesh_pairs.Count 1 'Release proof must retain each final mesh call'
    $immediate = Get-ImmediateLoadingSummary (Get-JsonLines $eventPath).events $eventReport
    Assert-Equal $immediate.first_frame_ms 25.0 'Use observed frame payload, not its later emission timestamp'
    Assert-Equal $immediate.final_frame_ms 81.0 'Final frame must preserve its own observed payload'
    Assert-Equal $immediate.report_consistency 'available-fields-agree' 'Current event/report fields must agree'
    Assert-Equal $immediate.report_state_ready_ms 82.0 'Report readiness must remain a separate endpoint'
    Assert-Equal $immediate.import_stages.Count 4 'All four import stages must remain available'
    Assert-Equal $immediate.finished_final_mesh_duration_ms 24.0 'Only explicit completed-call duration is summarized'

    # A process can stop after the first frame and a final mesh start. This must
    # retain the frame without manufacturing a mesh completion or ready report.
    $timeline[0..4] | ForEach-Object { $_ | ConvertTo-Json -Compress } | Set-Content $eventPath -Encoding UTF8
    $interrupted = Get-ImmediateLoadingSummary (Get-JsonLines $eventPath).events
    Assert-Equal $interrupted.first_frame_ms 25.0 'Interrupted imports must retain an observed first frame'
    Assert-Equal $interrupted.final_mesh_unfinished_calls 1 'Unfinished mesh calls must remain visible'
    Assert-Equal $interrupted.final_mesh_pairs[0].duration_ms $null 'Unfinished mesh duration must remain null'
    Assert-Equal $interrupted.final_mesh_pairs[0].completed $null 'Unfinished mesh must not imply a measured failed return'
    Assert-Equal $interrupted.report_state_ready_ms $null 'First frame cannot replace missing ready'
    Assert-Equal $interrupted.report_full_frame_ready_ms $null 'First frame cannot replace missing complete-model frame'
    Assert-Equal $interrupted.report_consistency 'report-unavailable' 'Interrupted logs must identify the absent report'
    Assert-Rejected { Assert-PreviewDiagnosticEvents $eventReportPath } 'A completed-report release gate must reject missing stage/mesh completion'
    $retained = Get-StepHotspotSummary $eventPath $processLog
    Assert-Equal $retained.loading_progress.first_frame_ms 25.0 'Hotspot export must retain immediate progress independently of product timing support'
    $timeline | Where-Object { $_.event -ne 'final_mesh_finished' } |
        ForEach-Object { $_ | ConvertTo-Json -Compress } | Set-Content $eventPath -Encoding UTF8
    Assert-Rejected { Assert-PreviewDiagnosticEvents $eventReportPath } 'A complete stage list cannot replace a missing final mesh finish'

    $timeline | ForEach-Object { $_ | ConvertTo-Json -Compress } | Set-Content $eventPath -Encoding UTF8
    $eventReport.first_frame_ms = 26.0
    $eventReport | ConvertTo-Json -Depth 8 | Set-Content $eventReportPath -Encoding UTF8
    Assert-Equal (Get-ImmediateLoadingSummary (Get-JsonLines $eventPath).events $eventReport).report_consistency 'conflict' 'A mismatched frame clock must be reported'
    Assert-Rejected { Assert-PreviewDiagnosticEvents $eventReportPath } 'Release gate must reject report/frame mismatch'
    $eventReport.first_frame_ms = 25.0
    $eventReport | ConvertTo-Json -Depth 8 | Set-Content $eventReportPath -Encoding UTF8
    $timeline[6].mesh_call_index = 2
    $timeline | ForEach-Object { $_ | ConvertTo-Json -Compress } | Set-Content $eventPath -Encoding UTF8
    $wrongPair = Get-ImmediateLoadingSummary (Get-JsonLines $eventPath).events $eventReport
    Assert-Equal $wrongPair.final_mesh_unfinished_calls 1 'A different call index cannot close an in-flight final mesh'
    Assert-Rejected { Assert-PreviewDiagnosticEvents $eventReportPath } 'Release gate must reject unmatched final mesh call indices'
    $timeline[6].mesh_call_index = 1
    $timeline[6].failed = $true
    $timeline | ForEach-Object { $_ | ConvertTo-Json -Compress } | Set-Content $eventPath -Encoding UTF8
    Assert-Rejected { Assert-PreviewDiagnosticEvents $eventReportPath } 'A complete report must reject a failed final mesh event'
    $timeline[6].failed = $false
    foreach ($invalidIndex in @($true, '1', 1.5)) {
        $timeline[6].mesh_call_index = $invalidIndex
        $timeline | ForEach-Object { $_ | ConvertTo-Json -Compress } | Set-Content $eventPath -Encoding UTF8
        Assert-Rejected { Assert-PreviewDiagnosticEvents $eventReportPath } 'Final mesh call indices must be positive numeric integers without coercion'
        Assert-Equal (Get-ImmediateLoadingSummary (Get-JsonLines $eventPath).events $eventReport).final_mesh_unfinished_calls 1 'Invalid index types must not close a mesh call in the local summary'
    }
    $timeline[6].mesh_call_index = 1

    # An actual warm preview may be rendered before the product total is known.
    # Preserve this zero observation while allowing a later nonzero report total.
    $timeline[2].geometry_total_products = 0
    $timeline[2].geometry_completed_at_first_frame = 0
    $timeline[2].before_geometry_complete_at_observation = $false
    $eventReport.preview_cache_hit = $true
    $eventReport.geometry_completed_at_first_frame = 0
    $eventReport.first_frame_before_geometry_complete = $false
    $timeline[5].strategy = 'topology-batches'
    $eventReport | ConvertTo-Json -Depth 8 | Set-Content $eventReportPath -Encoding UTF8
    $timeline | ForEach-Object { $_ | ConvertTo-Json -Compress } | Set-Content $eventPath -Encoding UTF8
    Assert-PreviewDiagnosticEvents $eventReportPath
    Assert-Equal (Get-ImmediateLoadingSummary (Get-JsonLines $eventPath).events $eventReport).first_model_frame.geometry_total_products 0 'Warm summary must not backfill a later product count'
    $oldEvents = Get-ImmediateLoadingSummary -Events @() -LoadingReport $eventReport
    Assert-Equal $oldEvents.status 'not-supported-or-events-unavailable' 'Older releases do not have the new event schema'
    Assert-Equal $oldEvents.first_frame_ms $null 'Older logs cannot manufacture immediate events from the final report'

    $results = @(
        [pscustomobject]@{ version = 'current'; round = 1; cache_phase = 'cold'; exit_code = 0; loading = [pscustomobject]@{ status = 'complete'; first_frame_ms = 100; ready_ms = 200; cache_hit = $false } },
        [pscustomobject]@{ version = 'current'; round = 2; cache_phase = 'cold'; exit_code = 0; loading = [pscustomobject]@{ status = 'complete'; first_frame_ms = 120; ready_ms = 220; cache_hit = $false } },
        [pscustomobject]@{ version = 'current'; round = 1; cache_phase = 'warm'; exit_code = 0; loading = [pscustomobject]@{ status = 'complete'; first_frame_ms = 10; ready_ms = 180; final_frame_ms = 170; full_frame_ready_ms = 180; preview_cache_hit = $true } },
        [pscustomobject]@{ version = 'current'; round = 2; cache_phase = 'warm'; exit_code = 0; loading = [pscustomobject]@{ status = 'complete'; first_frame_ms = 1; ready_ms = 2; cache_hit = $false } },
        [pscustomobject]@{ version = 'current'; round = 3; cache_phase = 'warm'; exit_code = 1; loading = [pscustomobject]@{ status = 'complete'; first_frame_ms = 1; ready_ms = 2; cache_hit = $true } },
        [pscustomobject]@{ version = 'current'; round = 4; cache_phase = 'warm'; exit_code = 0; loading = [pscustomobject]@{ status = 'complete'; first_frame_ms = 1; ready_ms = 2 } }
    )
    $cold = Get-LoadingMedians $results 'current' 'cold'
    $warm = Get-LoadingMedians $results 'current' 'warm'
    Assert-Equal $cold.samples 2 'Existing loading medians must remain cold-only'
    Assert-Equal $cold.first_frame_ms 110.0 'Cold first-frame median must remain unchanged'
    Assert-Equal $warm.samples 1 'Warm medians must exclude misses, failures and unsupported cache-hit reports'
    Assert-Equal $warm.first_frame_ms 10.0 'Warm first-frame median must only reflect confirmed hits'
    Assert-Equal $warm.final_frame_ms 170.0 'Final frame must remain a separate measurement from complete state'
    Assert-Equal $warm.full_frame_ready_ms 180.0 'Full-state-and-frame readiness must retain its own metric'
    Assert-Equal (Get-PreviewCacheHit ([pscustomobject]@{ cache_hit = $true })) $true 'Legacy cache-hit field must remain readable'
    Assert-Equal (Get-PreviewCacheHit ([pscustomobject]@{ preview_cache_hit = $false; cache_hit = $true })) $false 'Production cache-hit field must take precedence'
    Assert-Equal $warm.process_cpu_ms $null 'Unsupported metrics must remain null'
    Assert-Equal (Quote-NativeArgument 'D:\private model\large.step') '"D:\private model\large.step"' 'Native path quoting must remain compatible'
    Write-Host 'Measurement summary regressions passed: endpoint statistics, deduplicated redraws, STEP hotspots, immediate frames/stages, paired final mesh, interrupted logs, cold/warm admission and old-format compatibility.'
}
finally {
    Remove-Item $temporary -Recurse -Force
}
