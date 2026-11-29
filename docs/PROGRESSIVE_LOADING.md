# Progressive CAD loading in this fork

This version displays completed parts while a model is still being prepared. The
feature is enabled by default for normal **Open** operations. The original model,
assembly hierarchy and exact geometry remain the final result.

## What changes

1. **Measure the stages.** Each opened document produces a JSON report containing
   source-read, transfer, mesh/preview preparation, first rendered frame and ready
   times. The first-frame event comes from a real view redraw, not from an import
   callback.
2. **Prepare and publish parts progressively.** After the CAD reader transfers its
   document, the worker meshes distinct products using the same root-derived
   quality parameters as the existing mesher. It publishes independent triangle
   snapshots with their occurrence transforms and basic surface colors. Repeated
   instances reuse a product mesh.
3. **Keep the interface available.** The UI displays preview and final objects in
   batches. The Qt model hierarchy also populates in batches. Rotation, zoom and
   document close remain available; selection, measurement, explode, model edits,
   import into that document and export become available after completion.
4. **Reuse a validated preview when reopening a STEP file.** For a self-contained
   STEP source, the next open can display a cached mesh while the exact document
   is being imported. A full source-content hash, importer settings, mesh settings,
   application revision and OCCT version identify the cache. External-document
   references conservatively disable reuse.

The final object mapping and selection activation use bounded batches. A single
OCCT operation is not preemptible: one extremely complex part, original document
tree expansion, or one expensive redraw can still take longer than a UI budget.
This implementation does not stream partially parsed STEP syntax or provide
editable exact geometry before transfer completes. Cached previews can appear
earlier on a subsequent open.

## Manual test on Windows

Extract the portable ZIP and run `mayo.exe`. In **Options → Application**, the
settings are **Progressive loading** and **STEP preview cache**. In Chinese they
are **边加载边显示** and **STEP 预览缓存**. Both default to enabled.

Use a representative large assembly and check the following:

1. On the first open, parts should appear progressively after the file has been
   read and transferred. Rotate and zoom while more parts arrive.
2. When loading finishes, compare placements, colors and component count with the
   previous release. Try selecting a face, measuring, hiding a component and
   exporting. Temporary previews must have disappeared.
3. Close and reopen the same file. If it is eligible for the bounded preview
   cache, it should display its saved preview during exact import.
4. During another open, cancel through the task dialog, close the document, and
   try opening it again. Cancel waits for the current OCCT operation to reach a
   cancellation boundary; it never terminates a thread in the middle of an edit.
5. Recheck the previous infinite-face examples: the finite component must remain
   visible and Fit All must not expand around a boundaryless infinite face.

To save a report at a chosen path, open one model from a command prompt:

```bat
mayo.exe --loading-report "C:\temp\mayo-loading.json" "D:\models\assembly.step"
```

For an unattended benchmark, add `--quit-after-load`. This exits only after exact
objects and the hierarchy have finished, and the view has had a chance to render.
The benchmark/report switches require exactly one input file.

```bat
mayo.exe --quit-after-load --loading-report "C:\temp\mayo-cold.json" "D:\models\assembly.step"
```

The ordinary UI also saves `loading-reports/latest-loading.json` below Qt's local
application-data directory; the message log prints its full path. That default
file is replaced by the next completed or canceled load. Reports contain the
input path and timings, not CAD geometry.

### Optional isolated comparison

The following environment variables are intended for testing and diagnostics:

| Variable | Meaning |
| --- | --- |
| `MAYO_PROGRESSIVE_LOADING=0` | Use the previous whole-model meshing/display scheduling for comparison. |
| `MAYO_PREVIEW_CACHE=0` | Disable preview cache reads and writes while keeping progressive loading. |
| `MAYO_PREVIEW_CACHE_DIR=C:\temp\mayo-preview-test` | Use a separate directory for a cold/warm cache experiment. |
| `MAYO_LOADING_REPORT=C:\temp\loading.json` | Choose the same report destination as `--loading-report`. |

Unset the overrides to return to the saved UI settings. An empty, dedicated cache
directory gives a cold run; opening the same unchanged file again gives a warm
run if the first report says `preview_cache_saved: true`.

## Interpreting the report

| Field | Meaning |
| --- | --- |
| `status` | `complete`, `canceled`, or `failed`. |
| `first_frame_ms` | Time from the loading session start to an actual redraw containing preview or final geometry. `null` means none was observed. |
| `preview_before_worker_complete` | Whether that first frame occurred before the background import/preparation finished. |
| `ready_ms` | Time until the exact objects, selection activation and model hierarchy are ready. |
| `read_ms`, `transfer_ms` | Wall time in the CAD reader's file-read and document-transfer stages. |
| `mesh_preview_prepare_ms` | Wall time in meshing, snapshot preparation and producer backpressure. `mesh_ms` is an alias; neither field is pure mesher CPU time. |
| `tree_publish_ms` | Synchronous publication/expansion of the source document tree and its notifications. |
| `presentation_cpu_ms`, `max_ui_batch_ms` | Time in the loading controller's UI work, including tree publication. Separate Qt tree-population callbacks and render events are not included. These fields are not a guarantee on all UI latency. |
| `preview_cache_hit`, `preview_cache_saved` | Whether this load reused or saved a validated preview. |
| `source_hash_ms`, `cache_read_ms`, `cache_write_ms` | Cache-related work; cache reads can include waiting for the bounded display queue. |
| `preview_queue_wait_ms` | Cumulative worker time blocked by the bounded preview queue, including cache publication or live mesh publication. |
| `preview_products`, `preview_instances`, `exact_instances` | Prepared preview product count, actually displayed preview occurrences, and mapped final objects. Final count is recorded for the progressive path. |
| `peak_queued_preview_bytes` | Largest worker queue estimate. One oversized part may exceed the normal 32 MiB queue target. |
| `process_peak_memory_bytes` | Process high-water memory, not memory attributable solely to this document. |

Compare first-frame and ready times separately. Early visibility does not imply
that total import time or peak memory is lower. The most useful comparison uses
the same file, settings, machine and graphics driver with cold/warm state recorded.

## Limits and resource ownership

The worker owns the original XDE document until its task completes. Preview
packets contain copied triangulations, transforms and color values, without
references to mutable source labels or original faces. Only the GUI thread
creates or displays AIS objects. Final publication waits for the worker task to
finish; close/cancel keeps the document alive until that handoff is safe.

The producer queue has a target limit of 64 products / 32 MiB and wakes immediately
on cancellation. One larger product is permitted on an otherwise empty queue.
Cache files are capped at 128 MiB each and the cache directory at approximately
512 MiB. Invalid, corrupt, truncated or structurally unsafe data is rejected
before any cached preview is published. Writes use an atomic file replacement.
Complex materials, textures and advanced assembly styles are resolved by the
final exact presentation; the intermediate preview carries basic surface colors.

## Regression coverage and release gate

The new unit cases exercise shared and transformed occurrences, detached meshes,
root-derived mesh tolerance, face colors/orientation, infinite-face handling,
cancellation, corrupt cache rejection, atomic cache replacement and deferred IO
publication. Graphics cases cover display budgets, exact instance mapping,
pending visibility, cancel/restart and preservation of the user's camera.

`mayo-repro-progressive` generates `nested-512.step`: one root, 64 distinct
products and 512 nested occurrences. It round-trips through STEP and verifies the
number of solid occurrences. Windows CI opens this fixture with the real GUI,
checks cold and warm JSON reports, runs the existing regression suite and
retains its evidence with the downloadable package. Timing values are evidence
for that synthetic model and CI renderer, not a promised speedup for industrial
assemblies.

The release workflow publishes only after its Windows tests and portable-package
checks pass. The package uses the native graphics driver; CI-only Mesa DLLs are
excluded from the user download.
