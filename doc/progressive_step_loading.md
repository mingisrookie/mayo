# First-open STEP geometry previews

The progressive.3 and later paths publish completed STEP products during geometry
conversion. The earlier progressive.2 path started publishing only after the
complete STEP-to-XDE transfer, so its first frame could still follow a long
blank geometry-conversion stage.

## Import sequence

1. Read the STEP entity graph and preflight the product/assembly relationships.
   This stage does not convert the complete model. It resolves occurrence
   placements with OCCT's unit-aware SRR/NAUO rules and rejects ambiguous graphs
   before changing the source transfer bindings.
2. Convert one distinct leaf product with `STEPControl_Reader::TransferEntity`.
   Report completed geometry immediately, make a deep copy, generate a temporary
   lightweight display mesh, and enqueue its occurrences. After the first actual
   frame, continue converting products while a bounded pool meshes previously
   converted copies concurrently. Shared products are converted once.
3. Complete the ordinary STEPCAF transfer using the same reader and transfer
   process. It reuses the converted product bindings and creates the final XDE
   labels, names, colors and other attributes. Final meshing uses the user's
   existing full-root quality settings. Starting with progressive.4, assemblies
   already previewed during conversion use one complete-root mesher invocation;
   styled cache snapshots copy those existing final meshes without remeshing
   each product.
4. Publish the finished document on the UI thread, replace temporary presentations
   with the exact model, finish the model tree, and enable selection/measurement
   and export. Cache entries contain the final styled meshes, not the temporary
   coarse meshes. Final mapping and optional cache serialization overlap, and
   the final mapping batches share one completion refresh.

Text parsing and the first product conversion still precede the first visible
part. This is progressive geometry conversion, not a streaming STEP text parser.

## Ownership and responsiveness

`IO::Reader::PartialShape` owns copied geometry/topology and full occurrence
placements; it never contains source-document labels. The worker alone owns the
live STEP transfer process and source document. The display receives only newly
allocated mesh-only faces and copied triangulations with computed normals.
Boundaryless unmeshed infinite surfaces are excluded from temporary meshing,
including when embedded in a compound or shell.

The first queued product has a real-frame acknowledgement. Conversion waits until
the UI has rendered it, with cancellation wakeup and a one-second upper bound
for hidden or unexposed views. It does not sleep for a simulated loading effect.
Remaining products use the existing bounded queue (64 products/32 MiB target,
one oversized packet permitted on an otherwise empty queue), UI work budgets and
coalesced redraws. Rotation and zoom remain available throughout loading.

The camera initially fits available geometry. When final model bounds arrive it
may refit once, provided the user has not navigated away from the initial camera.
User camera changes are preserved.

## CPU concurrency

The STEP reader and its transfer process retain one owner. The reader's actor,
unit context and product binder map are mutable; simultaneous `TransferEntity`
calls on that same reader are not used. Parallel work consists of independent
detached-product meshes overlapping subsequent STEP conversion and UI rendering.

The pool starts after the first synchronous preview/frame. By default it uses
up to four mesh workers while reserving one hardware thread for conversion/UI
(one hardware thread selects serial mode). `MAYO_PREVIEW_WORKERS=0` selects the
synchronous comparison path; values 1 through 8 explicitly configure background
mesh workers. The number of queued, computing and publishing jobs together is
bounded by the worker count, with a minimum capacity of one for serial mode. The
reader can additionally own one incoming copy while waiting for admission.
Copied BRep geometry is released as soon as its mesh-only snapshot is created.

Each background product worker disables nested face-level meshing parallelism.
The first product and synchronous comparison mode retain OCCT's face-level
parallelism because no competing product mesh workers are active. Final
full-root meshing retains its existing OCCT parallel setting and starts after
the preview workers have drained. Mesh workers do not mutate `TaskProgress` or
the XDE document; cancellation reaches OCCT through an independent predicate.
Every exception, cancellation and import exit joins all workers and active
submissions before releasing their callback captures or publishing the document.

`preview_peak_active_jobs` counts overlapping computation, excluding queue waits
and publication. `preview_peak_inflight_jobs` is checked against
`preview_max_inflight_jobs`. `preview_mesh_jobs` excludes the initial synchronous
product (63 pooled jobs for the 64-product fixture).
`preview_mesh_jobs_before_geometry_complete` counts pooled jobs that start before
all source geometry is converted. It does not by itself prove simultaneous CPU
execution. `process_cpu_ms` is the process CPU-time delta over the loading-report
interval; dividing it by `total_ms` gives average CPU cores used by the process
during that interval. This includes conversion, mesh workers and UI work.

## Geometry and compatibility safeguards

The public product conversion entry applies root transformation rules by default.
Child products in an assembly require the recursive child-product rules instead.
The partial converter temporarily disables `ReadRootTransformation` under the
existing CAF lock, then restores it before the final STEPCAF import. Preflight
uses OCCT's own relationship transform calculation and reversal rule rather than
reimplementing STEP unit conversions. Product-local and occurrence placements are
each applied exactly once.

The implementation uses public APIs available in OCCT 7.8 and later; the Windows
release uses 7.9.3. Earlier OCCT versions use the existing complete-transfer path.
The initial supported path is a self-contained assembly with at least two
distinct leaf products and unambiguous product representations. External-file
assemblies, mapped-item graphs, ambiguous alternate representations, non-manifold
representations, and assemblies owning additional geometry retain the ordinary
import path. A single indivisible product is not subdivided by this change.

An additional independent top-level product no longer disables preview of an
otherwise supported assembly when it is proven to be metadata only. The
exception requires a `PRODUCT_DEFINITION_SHAPE`, no associated representation,
no parent or child assembly occurrence, and no other association that could
introduce indirect geometry. Only that product's participation in the preview
plan is omitted. The original STEP model is untouched, and the ordinary final
STEPCAF transfer still receives all roots, preserving the same final document
structure as a standard import. Empty assembly children, products with geometry,
shape aspects, indirect property representations and ambiguous relationships
remain subject to the conservative checks.

Cancellation is checked during preflight, product conversion, copy/preview work,
queue backpressure and UI consumption. The source document is not published
until its worker has finished all source-document work. Closing the document
still cancels and joins the task before destroying it.

## Complete-model readiness optimization

The conversion previews are temporary meshes on detached geometry. They do not
replace the requested final-quality mesh. The progressive.3 cache path invoked
the mesher separately for each product after conversion, even though previews
were already visible. Progressive.4 instead meshes the complete root once and
uses `snapshotMeshed()` to copy the final product meshes, colors and placements
for the cache. Parameters still come from the complete root and the user's
settings. If the source contains boundaryless infinite faces, final meshing
excludes those faces while retaining the source geometry and independent edges.

After import, final meshing, snapshot extraction and joining the preview workers,
the background task publishes `documentReady` with a release/acquire handoff.
The UI can start final mapping at this point. The background task then accesses
only the source file for cache-key revalidation and its detached cache snapshots;
it no longer reads or mutates source labels, geometry or triangulations. Cache
failure does not invalidate a successfully imported model. The document remains
in the loading state until the task has stopped, preserving close/cancel safety.

Final AIS mapping, preview removal and selection activation retain their small
UI work budgets. The loading scheduler suppresses automatic intermediate
refreshes during these batches, leaving the current preview on screen, and
refreshes after final replacement. User navigation redraws remain enabled.
This avoids repeatedly drawing both temporary and exact objects during the
handoff. No geometry, final display quality or selection work is omitted.

The report separates `document_ready_ms` (source ownership handoff),
`exact_publication_ms` (UI publication start), `presentation_complete_ms` (final
mapping, selection and tree complete), and `ready_ms` (all of those plus a stopped
worker). Remaining cache I/O is included in readiness if it outlasts presentation.
`bulk_final_mesh_ms` and `cache_snapshot_ms` separate the optimized final mesh
from snapshot extraction. `progressive_redraws` and `final_progressive_redraws`
count only loading-scheduler refresh requests, excluding user navigation and
the controller's final ready refresh.

## Immediate fallback diagnostics

Before a preview attempt returns `Unsupported`, it emits a diagnostic containing
a stable reason code, a readable explanation and the offending entity's actual
STEP `#` identifier. This uses `StepData_StepModel::IdentLabel`; OCCT's compact
in-memory entity index is not substituted for a file identifier. Global options
or version conditions are explicitly identified as global conditions. A proven
empty-root skip is logged separately. If another condition in the main assembly
still forces fallback, its own reason is therefore visible as well.

The reader's synchronous transfer-diagnostic callback bypasses the normal
import-message collector, which ordinarily waits until transfer returns. The GUI
importer forwards diagnostics to the application log and immediately writes and
flushes a JSON Lines sidecar. With an explicit report path this is
`<loading-report-path>.events.jsonl`. It starts
with a `load_started` event and appends `transfer_diagnostic` events with elapsed
milliseconds, UTC timestamp, level and message. The sidecar exists while loading
is still in progress and does not depend on successful completion or a final
JSON report. The completed report also records its `diagnostic_log` path.

For example, `--loading-report first-open.json` produces
`first-open.json.events.jsonl`. Without an explicit report path, every load gets
a unique `loading-<UTC timestamp>-<process id>-<document id>.events.jsonl` next
to `loading-reports/latest-loading.json` in the application's local data
directory, so simultaneous imports do not overwrite each other's diagnostics.
Search messages for `[STEP preview fallback]` or
`[STEP preview skipped empty root]`. A file-wide fallback preserves the standard
import behavior; diagnostics explain its cause rather than weakening unrelated
placement, representation or ownership checks.

## Verification contract

The fresh-cache GUI test uses a generated single-root STEP assembly containing
64 distinct products and 512 occurrences. No cached previews or synthetic delays
are used. The Windows package and Latest publication require all of:

- `preview_cache_hit == false` on the cold run.
- `geometry_total_products == 64`.
- `0 < geometry_completed_at_first_frame < geometry_total_products`.
- `first_frame_ms < geometry_complete_ms`.
- `first_frame_before_geometry_complete == true`.
- A completed final document with 512 instances.

`first_frame_ms` is recorded after the view's actual OCCT redraw. Geometry counts
are sampled at that frame. `geometry_complete_ms` is recorded immediately after
the last successful leaf conversion, before its geometry copy, mesh generation,
or XDE metadata processing. A failed or unobserved complete conversion cannot
produce a positive first-frame-before-geometry-completion result. A frame before
`worker_complete_ms` alone is insufficient evidence.

The report also separates `conversion_preview_ms` and `first_frame_handoff_ms`
from the existing cache, queue, transfer, meshing and presentation measurements.
These costs can increase total loading time even while reducing blank-screen
time; the release compares cold, warm and legacy loading in the same CI run and
retains its scheduling regression limit. Mesh preparation time sums concurrent
job durations and can exceed the corresponding wall time. The same Windows run
also opens a fresh-cache copy with `MAYO_PREVIEW_WORKERS=0`, checks identical
geometry/instance and first-frame guarantees, and records default/serial ready
time and CPU-use ratios. The concurrency gate requires overlapping mesh jobs
when more than one worker is configured, and bounds default ready time by
`max(1.5 * serial ready, serial ready + 500 ms)` as well as the legacy-path guard.
A particular model or machine is not promised a fixed speedup.

Progressive.4 also downloads the original progressive.3 portable release and
verifies its pinned SHA-256, version and source commit. On the same Windows
runner, STEP fixture and graphics driver, both executables receive one warmup
followed by five measured runs each, alternating which version runs first.
Every run has a new empty preview cache; warmup affects only operating-system
file/DLL caches. All measured runs must retain the first-frame/geometry and
512-instance correctness checks. The new version's median `ready_ms` must be
at least 10% lower than progressive.3, and its median first frame must not exceed
`max(previous * 1.25, previous + 50 ms)`. Test, package and publication stages
recalculate these gates from the retained raw reports. CPU time, memory and
individual measurements are preserved alongside the medians. This comparison
demonstrates the change on the public fixture, not a promised speedup for every
industrial model.

Regression tests compare early geometry and the final document with an ordinary
STEP import using noncommuting nested rotations/translations, repeated products,
intrinsic product placement, root placement, millimetre/inch/mixed units, names
and colors. They inspect the transfer process to confirm later products remain
unconverted at the first callback and the same product binders and source shapes
survive the final transfer. Additional tests cover detached mesh placement,
infinite-surface exclusion, final camera bounds, cancellation and external-file
fallback.

The separate `nested-512-empty-root.step` fixture adds an unrelated product with
a `PRODUCT_DEFINITION_SHAPE` and no shape representation to the unchanged
512-instance assembly. A fresh-cache GUI run must still render before all 64
geometric products finish converting and end with 512 instances. Its live
diagnostic sidecar must identify the skipped product by its original sparse
STEP identifier and contain no fallback. Lower-level tests cover both root
orders, compare complete hierarchy/attributes/geometry/placements with ordinary
import, inspect real transfer binders at the first preview, reject unsafe
lookalikes and verify diagnostics arrive before transfer or publication completes.

For a manual uncached run in PowerShell:

```powershell
$env:MAYO_PREVIEW_CACHE = '0'
.\mayo.exe --loading-report first-open.json .\model.step
```

The environment variable is optional for ordinary use; the new geometry path
is enabled by the existing progressive-loading setting. `MAYO_PROGRESSIVE_LOADING=0`
selects the legacy import/display path for comparison.
