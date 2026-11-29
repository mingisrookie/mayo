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
   lightweight display mesh, and enqueue its occurrences. Repeat for the remaining
   products. Shared products are converted once.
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
retains its scheduling regression limit.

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
