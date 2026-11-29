# Official Mayo and progressive Mayo: measurement protocol

This protocol preserves the requested comparison with the official release.
The official reference is `fougue/mayo` tag `v0.10.0`, commit
`f3edd21e77e1f597a65583e9af5beba06a0849ad`. A comparison with an earlier
custom progressive release is a separate comparison.

This document defines implementation and measurement boundaries. A published
release is qualified by the CI run and evidence linked from that release, not
by this protocol alone. Use actual complete reports to evaluate industrial-model
performance, retaining the executable, environment and endpoint for each run.

## Comparisons and their scope

| Comparison | What it establishes | What it does not establish |
| --- | --- | --- |
| Official Windows portable versus custom Windows portable, same machine and display | Actual package behavior for the user's Windows environment | Results measured on Linux cannot substitute for this |
| Official source Release versus custom source Release, same compiler, Qt, OCCT, allocator and display | Behavior of the different application code on controlled dependencies | It is not the original official binary; its dependencies differ from the official distribution |
| Original official Linux AppImage versus custom Linux build, same display | Behavior of the actual Linux distribution and custom build | Dependency differences remain a separate factor |
| `mayo-conv` import without export | Conventional STEP read, transfer and document construction without GUI or meshing | It does not exercise the custom progressive GUI loader, final presentation, selection, first frame or interaction |

The prepared source Release builds use GCC 14.2, Qt 5.15.15 and OCCT 7.8.1,
with `-O3 -DNDEBUG`. The existing development build uses `-O0` and must not be
used as a substitute for these Release builds. The official Windows and Linux
packages inspected for this comparison contain Qt 5.15.18 and OCCT 7.9.3.

The source-build and Linux observer checks described here do not establish a
same-machine Windows official-versus-custom timing result. A report from one
Windows executable remains a one-sided observation until both executables are
measured on that same machine with the same endpoints.

## Allocator control

The inspected official Windows and custom progressive.5 packages contain
identical `TKernel.dll` and `jemalloc.dll` bytes. Static inspection shows that
`Standard::GetAllocatorType()` returns `JEMALLOC` and `Standard::Allocate()`
directly calls `je_calloc`. Their OCCT allocator is fixed at build time.

The official `opencascade.conf` specifies `MMGT_OPT=1` and `MMGT_CLEAR=1`,
whereas the custom package omits those options. This is not an effective
allocator difference for these binaries. In OCCT, those environment variables
are read only by the `OCCT_MMGT_OPT_FLEXIBLE` implementation; the fixed native
and jemalloc implementations call their allocators directly. See
[OCCT 7.9.3 Standard.cxx](https://github.com/Open-Cascade-SAS/OCCT/blob/V7_9_3/src/Standard/Standard.cxx).

Runtime probes of the local OCCT 7.8.1 and original Linux AppImage OCCT 7.9.3
returned `NATIVE` before and after an allocation, both with no `MMGT_OPT` and
with values 0, 1 and 2. Setting `MMGT_OPT=1` therefore does not enable OCCT's
optimized allocator in those particular Linux libraries.

The Linux real-model profiler can explicitly preload a Linux allocator into
its child process. This is an independent test factor. Record the resolved
library path and SHA-256, and apply the same preload to the official and
custom processes in a comparison. A whole-process `LD_PRELOAD` is not identical
to the Windows OCCT build's compile-time jemalloc selection.

## What the official GUI actually exposes

The official GUI has `--settings`, `--log-file` and `--debug-logs`, but it has
no `--loading-report` or `--quit-after-load` option.

The text `Import time: Nms` comes from a worker timer around
`importInDocument().execute()`. For GUI imports, that operation includes file
reading, STEP transfer, BRep meshing, construction of the document model tree,
and destruction of the import reader. It posts document-entity notifications
to the GUI but does not wait for all GUI work to finish. See
[commands_file.cpp](https://github.com/fougue/mayo/blob/v0.10.0/src/app/commands_file.cpp)
and [io_system.cpp](https://github.com/fougue/mayo/blob/v0.10.0/src/base/io_system.cpp).

The import-time message is **not normally written to `--log-file`**.
`AppModule::emitInfo` sends it to `MainWindow::showMessage`, whose `Info` branch
creates a `WidgetMessageIndicator`. It does not call `qInfo`. The message can
be read from the displayed notification or captured by an explicit observer;
it must not be invented from an absent log entry. See
[mainwindow.cpp](https://github.com/fougue/mayo/blob/v0.10.0/src/app/mainwindow.cpp)
and [widget_message_indicator.cpp](https://github.com/fougue/mayo/blob/v0.10.0/src/app/widget_message_indicator.cpp).

The worker's `signalEnded` follows its import-time message. The GUI's task-end
slot removes the task widget and closes the task dialog when no task remains.
Document-entity slots separately create AIS objects, selection structures,
bounds and tree rows. Cross-thread slots are queued with `QTimer::singleShot`.
With the QOpenGLWidget backend, a redraw request calls `update()`, and the
actual OCCT redraw occurs later in `paintGL()`. Closing the task dialog alone
therefore does not prove that the final model frame has been rendered. See
[task_manager.cpp](https://github.com/fougue/mayo/blob/v0.10.0/src/base/task_manager.cpp),
[qt_signal_thread_helper.cpp](https://github.com/fougue/mayo/blob/v0.10.0/src/qtbackend/qt_signal_thread_helper.cpp),
[dialog_task_manager.cpp](https://github.com/fougue/mayo/blob/v0.10.0/src/app/dialog_task_manager.cpp)
and [widget_occ_view.cpp](https://github.com/fougue/mayo/blob/v0.10.0/src/app/widget_occ_view.cpp).

## Original binary: external visible-state comparison

Use this route when testing the original official package without any changes.

1. Use the same STEP file in place, identical application settings, window size,
   display scale, display mode, mesh quality, GPU and renderer. Set the same
   process allocator factor when running Linux comparisons. Close the other
   model process before each run.
2. Launch each application under an external process sampler. Start its
   monotonic clock immediately before process creation. Record process CPU,
   working set/RSS, kernel peak memory, executable hash and dependency versions.
3. Capture visible-state observations with their actual start and finish times.
   Record the last observation without geometry and the first with geometry.
   The first-visible endpoint is an interval between those observations.
4. Record a second interval for the transition to the complete visible model,
   with the loading dialog gone and the model tree populated. Capture the
   official import-time notification separately if it is available.
5. Use the same observations for the custom executable. Keep its internal
   `first_frame_ms` and `ready_ms` as additional columns, not replacements for
   one side of an externally measured comparison.

No percentage improvement should be computed by pairing an official manual or
screenshot endpoint with a custom internal endpoint. When observation intervals
overlap, the measurement may not resolve which executable is faster.

This method does not measure millisecond input-to-frame latency. Repeated
screenshots, video encoding or screen polling also consume resources; record
their cadence and apply the same method to both versions. Keep captures of the
private model outside public repositories, releases and CI artifacts.

## Optional source-build observer

A timing-only observer has been implemented and compiled in a separate official
v0.10.0 worktree. Native QWidget and QOpenGLWidget fixture smoke runs completed
through their existing final rendering paths. The observer is not part of the
official distribution or the custom portable package. Its patch hash and the
unmodified upstream commit are recorded separately with the private benchmark
evidence. It does not call `processEvents`, add waits, change threading, request
extra redraws, alter mesh settings, activate selection or change import algorithms.

The official loading observer uses a monotonic import clock and corresponding
application boundaries to the custom loader's existing reports. Enable it through
`MAYO_BENCHMARK_REPORT`; set `MAYO_BENCHMARK_QUIT=1` for an automated fixture
run or omit it to preserve the window for real interaction. Loading events are
retained in memory and written as a small final report. The separate interaction
trace described below writes JSONL during input and redraw; its monotonic clock
has a different origin. Logging overhead remains part of the measurement method.

| Event | Observation point | Meaning |
| --- | --- | --- |
| `import_requested` | Common per-file entry in `FileCommandTools::openDocumentsFromList`, before choosing a loader | Shared application-level clock origin, distinct from process-launch time |
| `worker_finished` | Existing task completion, with success/abort state | Import worker stopped; not GUI ready |
| `exact_mapping_complete` | End of the existing mapping work for all model root entities | All final model presentations created; no added rendering |
| `tree_population_complete` | End of the existing tree population for that document | Final tree rows available |
| `model_frame_rendered` | Return from existing OCCT `Redraw()` calls, associated with the loaded document and its model-presentation generation | Renderer finished a model frame; not physical display presentation |
| `full_state_ready` | Worker finished, final mapping complete and final tree population complete | Comparable software-ready boundary |

The frame observer must distinguish actual model geometry from the view cube,
trihedron and empty background. Associate frames with the generation of model
presentations they actually render. Record the first model frame and a frame
containing all final presentations separately. If the final frame occurred
before worker cleanup finished, retain that frame's generation and timestamp;
do not force a new paint merely to manufacture a completion event. If a final
frame cannot be established, report it as unobserved.

The hook files are `commands_file.cpp`, `gui_document.cpp`,
`widget_model_tree.cpp`, `widget_occ_view.cpp`, the existing application-exit path
and a small loading-observer utility. Interaction observation additionally hooks
the existing `widget_occ_view_controller.cpp` input dispatch and registers the
viewport from `widget_gui_document.cpp`; it uses a separate trace utility.
The custom incremental mapping and tree population must be observed at their
actual completion, rather than at the enqueue operation. Label results as
**official source with timing observer**, never as an unmodified official
package's built-in loading report. Keep the patch and both build manifests
alongside the measurement evidence.

The private official observer's `process_cpu_ms` is a whole-process counter at
completion, including application startup. The custom loading report subtracts
its import-session starting counter. Those two internal CPU fields therefore
must not be treated as an identical interval. The common external sampler's
process-lifetime CPU/RSS samples provide a separately labelled shared boundary.
Its final `wait4` counters include subsequent interaction and cleanup. Historical
custom releases without `final_frame_ms` cannot supply that endpoint retroactively;
retain their software-ready measurement without inventing a final-frame value.

### Official input-to-frame observer

The isolated official source also has a timing-only interaction observer. It
has been compiled and exercised with a synthetic fixture and actual desktop
mouse input on the Linux QOpenGLWidget backend. Input sequence, document,
viewport, first subsequent explicit redraw and elapsed-time calculations were
checked against the resulting trace. This establishes the observation path;
it is not an industrial-model benchmark or a same-machine Windows comparison.
The native QWidget loading smoke above does not by itself validate interaction
latency on that backend.

With `MAYO_BENCHMARK_REPORT` enabled, the default output is
`<report-directory>/<report-basename>.interaction.jsonl`.
`MAYO_BENCHMARK_INTERACTION_FILE` optionally overrides that path. The private
observer does not depend on `MAYO_INTERACTION_TRACE_FILE`, which the shared
wrapper clears for official runs. Without the benchmark-report opt-in, it does
not create an interaction log. Omit `MAYO_BENCHMARK_QUIT` to keep the loaded
application available for input.

| Record or field | Boundary |
| --- | --- |
| `input_ms` | Inside the existing Qt input event filter immediately before input handling; operating-system delivery is excluded. |
| `input_handled.latency_ms` | Input dispatch to the handler's return, including any original synchronous implicit OCCT camera rendering. |
| `frame_rendered.latency_ms` | Input dispatch to the first subsequent existing visible widget redraw completion, including synchronous rendering and any Qt paint wait. |
| `redraw_ms` | Duration of the existing explicit widget `Redraw()` call only; earlier implicit OCCT renders are not separate samples in this field. |
| `redraw_index` | Per-view index of explicit widget redraws, not a census of all low-level OCCT render calls. |
| `phase=ready` | The loading observer had completed its full-model state and frame checks when this input arrived. |

The observer does not replace OCCT FrameStats or request a redraw. On
QOpenGLWidget, frame completion follows the existing restoration of Qt GL state;
later Qt composition and physical monitor presentation are outside the boundary.
For a synchronous QWidget redraw, the frame record can precede the handler-return
record. Associate records by `seq` and document, not by their line order.

Every pending input receives its own latency to the first following widget
frame. If several dispatched inputs share a frame, deduplicate copied
`redraw_ms` values by `(document_id, redraw_index)`. Separately, a fast injected
drag can produce fewer delivered Qt motion events than path points. That
input compression does not demonstrate that multiple dispatched inputs shared
one frame. Report actual delivered rotation events and unique matched frames.
The recorded fixture interaction validated event/frame matching but did not
exercise that multiple-inputs-to-one-frame case.

Compare ready rotation samples using `event=frame_rendered`, `action=rotate`
and `phase=ready`. P50 is the arithmetic median, averaging the middle two values
for an even sample count. P95 is the nearest-rank value at sorted one-based
position `ceil(0.95 * N)`. Missing or interrupted frames are not zero-duration
samples. Keep unrelated paints separate from rotation-associated redraws.

Use the same backend, viewport size, DPR, mesh/display settings and starting
camera. Wait for loading and camera animation to finish. When using a default
left-button CUA drag, set both applications to Mayo navigation style, then apply
the same normalized path wholly inside the viewport and away from controls.
Keep the path, trial order and pauses with the private evidence. Qt event
timestamps, trace startup and import startup have different clock origins;
do not subtract their absolute values from one another. Tool-return time and
screenshot duration are not application input-to-frame latency.

The current shared wrapper's `metadata.interaction_trace_enabled` describes its
custom-build `--trace-interaction` option only. For the private official observer,
use its patch manifest and actual JSONL `trace_started` header to establish
whether interaction tracing was active. Keep tracing and output-storage
conditions comparable across the measured executables.

## STEP reader lifetime and transfer-stage accounting

The progressive implementation destroys STEP readers after the synchronous
`transferCompleted` callback returns and before final meshing. The target XDE
document handle retains the completed geometry, placements and attributes;
the parsed STEP graph and reader-only transfer data no longer need to overlap
meshing. The callback is the last valid access to its `Reader&`. Other file
formats retain their existing reader lifetime. This change does not alter the
official observer's import algorithm.

Reader destruction now falls inside the custom loading report's `transfer_ms`.
An increase in that stage alone can therefore reflect earlier cleanup, not a
slower geometry conversion. Per-product conversion timing and
`final_document_transfer_ms` retain their previous boundaries, as do `ready_ms`,
`final_frame_ms` and `full_frame_ready_ms`. Compare those complete endpoints and
measured memory under identical settings. Releasing ownership does not guarantee
that an allocator immediately returns freed pages to the operating system.

## Final-mesh batches and live completion evidence

For absolute mesh deflection, the progressive final-mesh path groups independent
topology components into sequential batches. It computes the mesh parameters once
from the original root and reuses those parameters for every batch. It does not
derive a tighter tolerance from each small batch, change the source XDE hierarchy,
or identify products by name or geometric similarity. Underlying shared topology
is kept in the same component; a component larger than the target budget remains
whole. Each completed batch releases its mesher and temporary discrete model
before the next batch starts. Existing face-level parallelism remains enabled
inside a batch. `Relative=true` keeps the original whole-root operation because
OCCT derives additional relative-deflection information from that operation's
input shape.

The face and edge budgets are packing targets, not process-memory limits. Final
triangulations still belong to the source document and accumulate across batches;
final presentation, selection data and graphics buffers also require memory.
Releasing a temporary model does not establish a specific RSS reduction. Measure
the real peak and full-ready endpoints before claiming a performance benefit.
OCCT already deduplicates repeated placed faces internally; instance count alone
is not evidence that the original whole-root mesher converted every instance
independently.

The sidecar now writes `first_model_frame` and `final_model_frame` at their actual
loader observations, using the same monotonic clock and values as the final
loading report. It also writes `import_stage_finished`, `final_mesh_started`,
`final_mesh_plan`, per-batch start/finish events, and `final_mesh_finished`.
These records are flushed as they happen, so an interrupted run can retain an
observed first frame and completed stages without pretending it became ready.
Batch events include current resident memory where supported, process peak
memory, topology counts when available, and cancellation/failure state. Missing
topology counts on the relative whole-root path are null, not zero.

For a plan event, `duration_ms` is planning time; for a batch-finished event it
includes that batch's mesher construction, execution and destruction. The outer
final-mesh event includes planning and diagnostics as well. The historical report
field `bulk_final_mesh_ms` retains its name for compatibility and covers the
complete final-mesh operation across all batches. Do not add nested batch times
to that outer duration, or equate an unfinished batch with zero time. Separate
root calls are identified by `mesh_call_index`; report `final_mesh_plans` retains
their individual plans rather than treating overlapping topology in different
roots as globally unique.

## Linux native GUI sampler

`scripts/benchmark-gui-process.py` runs all three source versions under the same
external sampler. Every run uses a new output directory, separate XDG settings
and a fresh preview-cache directory. An explicit `--preview-cache-dir` enables a
documented warm reopen. `--backend opengl` selects QOpenGLWidget and `native`
selects QWidget through the application setting loaded before GUI creation.
Use the same backend, window geometry, renderer, mesh settings and display for
every comparison. The default keeps the window open for real interaction.

The sampler records CPU, RSS and system available memory every 500 ms by default.
Its optional RSS and available-memory guards terminate only the child process;
guarded or incomplete runs are not successful full-load measurements. Child
`LD_PRELOAD` is controlled separately from the sampler. An optional private
`--timing-shim` can precede the same allocator preload in every compared arm.
The library hash and enabled environment variables are recorded; the shim is
not distributed in the portable package. Its five-second snapshots occur at
instrumented function returns, so long in-flight calls are absent until they
finish. Inclusive nested call times overlap and must not be added together.

```sh
python3 scripts/benchmark-gui-process.py \
  --exe /absolute/path/to/official-observer-release/mayo \
  --file /private/path/model.step --out /private/path/results/official-gui-01 \
  --label official-v0.10.0-source-observer --mode official-observer \
  --backend opengl --allocator-preload /lib/x86_64-linux-gnu/libjemalloc.so.2
```

For custom versions, use `--mode custom` and optionally `--trace-interaction`.
For the original AppImage, use `--mode original-package --embedded-runtime`;
there is no internal ready/automatic-quit endpoint. This mode requires external
visible-state observations. None of these scripts copies or uploads the STEP
file. Keep private model captures, cached previews and function profiles out of
public CI evidence.

## Linux conventional-import sampler

`scripts/benchmark-import-process.py` runs an unmodified `mayo-conv` with
`--no-progress`, an explicit settings file and **no export argument**. This is
a valid import-only invocation in official v0.10.0. Without a mesh export,
the CLI does not request BRep meshing. The tool records:

- `imported_observed_ms`: process launch to observing `INFO: "Imported"` on the
  output pipe, including startup and output delivery.
- `process_exit_ms`: externally observed process termination, including cleanup
  and up to one sampling interval of detection delay.
- `cpu_ms` and `peak_rss_bytes`: kernel `wait4` accounting for the complete child
  process, including its threads, excluding the observer.
- periodic CPU/RSS samples, exit status, timeout or protective RSS cancellation,
  executable/settings hashes and the explicit allocator preload hash.

The default does not inject `LD_PRELOAD` into the child, even if the invoking
shell defines it. `--allocator-preload` sets it only for the child. This makes
the allocator factor explicit without changing the Python observer's allocator.
The executable's own compiled allocator must still be recorded separately.

Example, after configuring the local matching runtime environment:

```sh
python3 scripts/benchmark-import-process.py \
  --exe /absolute/path/to/official-release/mayo-conv \
  --file /private/path/model.step \
  --out /private/path/results/official-01 \
  --label official-v0.10.0-source-release \
  --allocator-preload /lib/x86_64-linux-gnu/libjemalloc.so.2
```

Use a new output directory for every run. With no `--settings`, the tool creates
an empty INI to avoid silently loading cached application settings. It reads
the source model in place, does not export geometry and does not flush the
operating system's file cache. A missing completion marker, cancellation or
nonzero process exit is not a successful timing sample.

## Progressive.6 release checks

The release scripts enforce the following checks; passing static script
validation alone does not establish that the Windows CI run passed:

- Advance the tag, artifact names, package metadata and release notes together.
- Preserve the existing eight CTest targets, navigation screenshots, ordinary
  512-instance fixture, independent-empty-root fixture, diagnostics sidecars,
  cold/warm/serial checks, stage ordering, cancellation and package integrity.
- Preserve the existing five alternating progressive.3 comparison and its
  complete-ready improvement gate. Do not rename that baseline as official Mayo.
- Add a separate same-run progressive.5 comparison to expose regressions against
  the version the user actually tried. Keep individual runs, first frame, full
  ready, CPU and peak memory. Its five-run ready median must stay within
  `max(1.10 * v5, v5 + 50 ms)` and its first-frame median within
  `max(1.25 * v5, v5 + 50 ms)`. These tolerances apply only to the public fixture.
- Verify v2 streaming-cache cold saves and warm hits, independent file/decoded/
  queue/packet budgets, content counts and reason codes. Require an observed
  final frame and a consistent `full_frame_ready_ms` for current-version runs.
- Run the local Windows measurement helper's pure-data regression test, retain
  its proof, and verify that proof again during packaging and publishing.
- Validate the navigation regressions for the new redraw behavior, including
  computed/hidden-line mode. Report actual redraw timing and distinct rendered
  frames separately from input-to-frame latency: multiple inputs can share one
  rendered frame.
- Include an official comparison section that states the package/build,
  environment, endpoint and measurement status. If only Linux has been measured,
  keep Windows same-machine results explicitly pending.
- Keep private real-model timings and captures separate from public synthetic
  fixture evidence. The synthetic CI performance gate cannot establish the
  improvement of another industrial model.
