# First-open STEP geometry previews

The progressive.3 path publishes completed STEP products during geometry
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
   existing full-root quality settings.
4. Publish the finished document on the UI thread, replace temporary presentations
   with the exact model, finish the model tree, and enable selection/measurement
   and export. Cache entries contain the final styled meshes, not the temporary
   coarse meshes.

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

Cancellation is checked during preflight, product conversion, copy/preview work,
queue backpressure and UI consumption. The source document is not published or
destroyed until its worker has finished.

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

Regression tests compare early geometry and the final document with an ordinary
STEP import using noncommuting nested rotations/translations, repeated products,
intrinsic product placement, root placement, millimetre/inch/mixed units, names
and colors. They inspect the transfer process to confirm later products remain
unconverted at the first callback and the same product binders and source shapes
survive the final transfer. Additional tests cover detached mesh placement,
infinite-surface exclusion, final camera bounds, cancellation and external-file
fallback.

For a manual uncached run in PowerShell:

```powershell
$env:MAYO_PREVIEW_CACHE = '0'
.\mayo.exe --loading-report first-open.json .\model.step
```

The environment variable is optional for ordinary use; the new geometry path
is enabled by the existing progressive-loading setting. `MAYO_PROGRESSIVE_LOADING=0`
selects the legacy import/display path for comparison.
