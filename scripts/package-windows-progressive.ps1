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
    'test-progressive-step-fixture', 'test-io', 'test-measure')
$commit = (git -C $source rev-parse HEAD).Trim()
if ($LASTEXITCODE -ne 0) { throw 'Cannot resolve the build revision.' }

if ($Phase -eq 'Test') {
    if (!$MesaRoot) { throw '-MesaRoot is required for the CI graphics tests.' }
    $MesaRoot = (Resolve-Path $MesaRoot).Path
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
        $guiEvidence = Join-Path $evidence 'progressive-gui'
        New-Item $guiEvidence -ItemType Directory -Force | Out-Null
        foreach ($mode in @('cold', 'warm')) {
            $reportPath = Join-Path $guiEvidence "$mode.json"
            Invoke-GuiLogged (Join-Path $bin 'mayo.exe') @('--loading-report', $reportPath,
                '--quit-after-load', $progressiveSample) (Join-Path $guiEvidence "$mode.log")
            $verified = Read-VerifiedLoadingReport $reportPath $fixture.instances ($mode -eq 'warm') $fixture.products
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
            @{ Name = 'legacy'; Report = $legacyReport }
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
        @{
            commit = $commit; tag = $ReleaseTag; fixture = $fixture
            cold = $coldReport; warm = $warmReport; serial = $serialReport; legacy = $legacyReport
            cold_geometry_progress_passed = $true
            preview_concurrency_passed = $true; parallel_guard_passed = $true
            parallel_ready_limit_ms = $parallelReadyLimit
            parallel_to_serial_ready_ratio = $parallelReadyRatio
            scheduler_guard_passed = $true; scheduler_ready_limit_ms = $readyLimit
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
        foreach ($name in @('progressive', 'progressive-loading')) {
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
$guiProofPath = Join-Path $evidence 'gui-progressive-passed.json'
if (!(Test-Path $guiProofPath)) { throw 'The actual GUI cold/warm loading checks did not pass.' }
$guiProof = Get-Content $guiProofPath -Raw | ConvertFrom-Json
if ($guiProof.commit -ne $commit -or $guiProof.tag -ne $ReleaseTag -or $guiProof.fixture.instances -ne 512 `
    -or !$guiProof.cold_geometry_progress_passed -or !$guiProof.scheduler_guard_passed `
    -or !$guiProof.preview_concurrency_passed -or !$guiProof.parallel_guard_passed) {
    throw 'GUI evidence does not match this source revision and release tag.'
}
$coldReport = Read-VerifiedLoadingReport (Join-Path $evidence 'progressive-gui/cold.json') 512 $false 64
Read-VerifiedLoadingReport (Join-Path $evidence 'progressive-gui/warm.json') 512 $true 64 | Out-Null
$serialReport = Read-VerifiedLoadingReport (Join-Path $evidence 'progressive-gui/serial.json') 512 $false 64
Assert-VerifiedPreviewConcurrency $coldReport $false
Assert-VerifiedPreviewConcurrency $serialReport $true
if ($coldReport.ready_ms -gt [Math]::Max(1.5 * [double]$serialReport.ready_ms, [double]$serialReport.ready_ms + 500.0)) {
    throw 'The parallel/synchronous timing comparison did not pass.'
}

$packageName = "mayo-$ReleaseTag-windows-x64-portable"
$stage = Join-Path $output $packageName
if (Test-Path $stage) { throw "Stage already exists; use a fresh output directory: $stage" }
New-Item $stage -ItemType Directory | Out-Null
foreach ($name in @('mayo.exe', 'mayo-conv.exe')) { Copy-Item (Join-Path $bin $name) $stage }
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
Copy-Item (Join-Path $source 'docs/PROGRESSIVE_LOADING.md') $stage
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

samples/progressive/nested-512.step 是公开合成装配：1 个根装配、64 种零件、512 个实例。
可在命令行运行以下命令，退出时生成包含实际首帧、各阶段耗时及缓存状态的 JSON：
mayo.exe --loading-report first-open.json --quit-after-load samples\progressive\nested-512.step
再次运行并更换报告文件名，可比较缓存复用情况。计时不保证对所有工业模型同比例改善。

verification 目录记录本次全部 $($regression.ctest_passed) 个 CTest 的结果、三种无限面
复现的五种显示状态截图、包围盒和显示前后 BREP 字节一致性。
progressive-gui 记录实际 mayo.exe 对合成装配的首次/再次加载：均完成 512 个实例。
首次打开未命中缓存，实际首帧发生在几何转换完成之前，且首帧时完成转换的零件数
少于总数；报告字段为 first_frame_before_geometry_complete、geometry_complete_ms、
geometry_total_products 和 geometry_completed_at_first_frame。仅在网格化结束前显示不算通过。
均在后台任务完成前捕获实际预览首帧，首次保存预览缓存、再次命中缓存。
serial.json 使用独立空缓存和 MAYO_PREVIEW_WORKERS=0，记录关闭预览并发后的同步对照，
也必须在全部几何转换完成前显示首帧，并最终完成 512 个实例。
默认配置超过 1 个网格工作线程时，自动验证要求实际计算重叠，而不只是创建了多个线程。
preview_peak_active_jobs 记录同时计算的峰值；preview_peak_inflight_jobs 受
preview_max_inflight_jobs 限制。preview_mesh_jobs 只计首个同步零件之后的任务，样例为 63 个。
legacy.json 记录关闭渐进加载后的完整加载对照；该模式不填充渐进显示的实例计数。
timing-summary.json 记录同次运行的耗时对照。自动检查使用宽松的调度回退上限：
每次渐进加载的就绪时间不超过 max(旧路径的 4 倍, 旧路径 + 1500 ms)。
默认并发就绪时间也不超过 max(同步预览的 1.5 倍, 同步预览 + 500 ms)。
process_cpu_ms 与 total_ms 使用相同测量区间；两者之比表示平均 CPU 核当量，
例如 2.0 表示平均约两个逻辑 CPU 的工作量，不等于整机 CPU 使用百分比。
conversion_preview_ms 是网格计算时长的总和，并发时可能大于实际经过的时间。
这用于拦截额外等待，不保证渐进模式总耗时更短，也不保证工业模型取得相同表现。
CI 图形验证使用 Mesa；本便携包不含 Mesa opengl32.dll，使用机器的显卡驱动。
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
    preview_worker_default = 'up to 4, reserve one core; single-core uses synchronous mode'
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
