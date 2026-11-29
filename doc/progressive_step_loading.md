# First-open STEP geometry previews

The progressive.3 and later paths publish completed STEP products during geometry
conversion. The earlier progressive.2 path started publishing only after the
complete STEP-to-XDE transfer, so its first frame could still follow a long
blank geometry-conversion stage.

This document describes implementation behavior, regression coverage and
measurement boundaries for progressive.7 and related releases. A published
build's qualification is established by the CI run and evidence linked from
that release; the [release workflow](../.github/workflows/release_windows_progressive.yml)
defines its checks. Performance on an industrial model must be assessed from
actual run reports under the stated settings. Source behavior and synthetic
fixture coverage do not establish a speedup for another model or machine.

## Import sequence

1. Read the STEP entity graph and preflight the product/assembly relationships.
   This stage does not convert the complete model. It resolves occurrence
   placements with OCCT's unit-aware SRR/NAUO rules and rejects ambiguous graphs
   before changing the source transfer bindings.
2. Initialize the existing reader through a non-null empty
   `STEPControl_Reader::TransferList`, then convert distinct leaf products through
   its `XSControl_TransferReader::TransferOne(..., rec=true)`. This progressive.6
   path preserves the recorded transfer bindings while obtaining the preview
   shape directly from its binder. Report completed geometry immediately, make
   a deep copy, generate a temporary lightweight display mesh, and enqueue its
   occurrences. After the first actual frame, continue converting products while
   a bounded pool meshes previously converted copies concurrently. Shared
   products are converted once.
3. Complete the ordinary STEPCAF transfer using the same reader and transfer
   process. It reuses the converted product bindings and creates the final XDE
   labels, names, colors and other attributes. After the synchronous
   `transferCompleted` callback returns, destroy the STEP reader before final
   meshing. The target document retains the completed geometry and attributes.
   Final meshing uses the user's
   existing full-root quality settings. Progressive.7 meshes independent topology
   components in sequential batches with those same absolute parameters; relative
   deflection retains a complete-root operation. The
   final STEPCAF path also performs the ordinary edge-regularity encoding.
4. Publish the finished document on the UI thread, replace temporary presentations
   with the exact model, and finish the model tree. Published occurrences become
   selectable while remaining presentations are populated; measurement and
   export become available after loading completes. Progressive.6 shares the
   already produced temporary previews with a bounded cache writer. If conversion
   previews are unavailable, it shares the mesh snapshots already required by
   the later display path. Final mapping and optional cache serialization
   overlap, and final mapping batches share a completion refresh.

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

## View navigation and model-tree selection

Starting with progressive.5, view clicks dispatch camera actions before checking
whether the source model is available for selection. TOP and FRONT therefore
work while the STEP reader owns the document. A user camera-change flag is set
when a cube/named-view animation starts, on a navigation drag, on wheel zoom,
and on Fit All. Later model bounds cannot overwrite an already displayed view
chosen by the user. Choosing TOP or FRONT before any geometry exists preserves
that orientation while allowing the first visible geometry to fit on screen.

Progressive.6 also removes a duplicate redraw from controller camera edits.
OCCT's immediate-update mode could synchronously render during a rotation or pan,
after which the widget performed its explicit redraw as well. The controller
temporarily suspends immediate updates while changing the camera, restores the
previous setting, and requests the widget refresh explicitly. Qt can coalesce
several camera changes into one paint on the QOpenGLWidget backend; the native
QWidget backend retains its synchronous refresh behavior.

Camera-dependent computed presentations, including hidden-line removal, use
`Update()` at that refresh; an unchanged-camera refresh uses `Redraw()`. Mesh
quality, display mode, MSAA, resolution scale, selection and camera animations
retain their existing settings. Renderer-count regressions check both widget
scheduling paths and both initial immediate-update states, and compare the final
camera and computed-presentation pixels with the direct OCCT behavior. These
checks establish the removed redundant work; application latency still depends
on the model, renderer and event queue.

Tree interaction has three distinct stages:

| Stage | Available interaction |
| --- | --- |
| STEP conversion and detached preview | Rotate, zoom and use the view cube. The importing document has no published XDE occurrence hierarchy yet; its document row explains this, and temporary CAD previews are not selectable. Other completed documents in the same tree remain usable. |
| Source document published; final presentations/tree still populating | Published tree occurrences can be selected or hidden. Mapped final graphics select their exact occurrence in the tree. A tree selection made before that occurrence is mapped is applied when mapping reaches it. |
| Loading complete | Full bidirectional instance selection, measurement and export. |

The tree index is keyed by document and occurrence node, not by the shared
product definition. Picking one placement of a repeated part reveals its
ancestors, makes that occurrence current, scrolls to it and selects it. A tree
selection reconciles the graphics selection to the application selection set;
it does not toggle every related object. Parent/child overlap and repeated
notifications therefore cannot accidentally deselect an intended occurrence.
Changing a 3D selection publishes one added/removed diff, avoiding transient
double selection and repeated tree/property synchronization. These changes do
not expose source labels while the importer may still modify them.

## CPU concurrency

The STEP reader and its transfer process retain one owner. The reader's actor,
unit context and product binder map are mutable; simultaneous product-conversion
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
meshing retains its existing OCCT parallel setting within each batch and starts after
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
were already visible. Progressive.4 introduced complete-root meshing followed by
`snapshotMeshed()` copies of the final product meshes for caching. Progressive.6
reuses existing preview packets for the cache, removing that cache-only final
snapshot pass. Progressive.7 further batches independent topology components
during final meshing. Final parameters still come
from the complete root and the user's settings. Boundaryless infinite faces are
excluded from meshing while their source geometry and independent edges remain.

### Sequential final-mesh batches in progressive.7

The final mesher builds temporary discrete representations of faces, edges and
pcurves in addition to the triangulations that remain in the document. For an
absolute deflection, the progressive path groups independent topology components
and runs a separate mesher for each batch. Each mesher and its temporary model
are destroyed before the next starts. The parameters are computed once from the
original complete root; a smaller batch does not receive a tighter deflection.

The planner conservatively keeps shared underlying face, edge and vertex topology
together. It preserves the first encountered shape location/orientation for the
actual mesher input, follows OCCT's face/edge discovery rules, and does not compare
product names or geometric similarity. It does not change the source assembly,
copy its BRep geometry, clean existing triangulations, or collect presentation
styles and occurrence lists. Complete finite faces and independent geometric
edges remain eligible. Existing protection for unbounded unmeshed faces remains
in effect without deleting them from the document.

The default packing targets are 2,048 unique faces and 8,192 discovered edges.
A connected component that exceeds a target occupies its own batch and is never
cut apart. These targets do not impose a hard process-memory limit: final meshes,
the source document, display objects and graphics buffers still consume memory.
Face-level parallelism is preserved inside each batch. The source document is
published only after every batch succeeds. Cancellation and exceptions retain the
same source-document ownership and cleanup rules.

`Relative=true` retains the original whole-root mesher because OCCT uses that
operation's shape bounds to derive relative deflection. In that path the optional
topology counts are unavailable, rather than reported as zero. Regression cases
compare whole-root and batched results at the same precision, including shared
edges, periodic seams, repeated placements, existing meshes and cancellation.
Actual speed and memory changes require complete run measurements.

### Releasing the STEP reader before final meshing

The STEP reader retains its parsed entity graph, transfer bindings and auxiliary
maps after the geometry and attributes have reached the target XDE document.
Keeping that reader until the entire import returns makes those temporary
structures overlap the memory required by final meshing.

For STEP imports, `IO::System` now destroys the complete reader after the
synchronous `transferCompleted` callback returns and before entity postprocessing
or final meshing begins. The callback remains the last valid access to the
`Reader&`; it must not retain that reference. The progressive loader first joins
its detached preview workers, then reads the external-dependency status and
copies the final bounds during that callback. The retained target-document
handle and its XDE labels continue to own the completed shapes, assembly
placements, names, colors and other attributes. Resolved external-file shapes
have already been transferred into that same document.

The cleanup guard also releases the STEP reader when transfer is canceled or
fails, including an exception from the completion callback. Other formats keep
their existing reader lifetime. Releasing reader ownership reduces overlap with
final meshing; it does not require an allocator to return freed pages to the
operating system immediately. Memory results must still come from the actual
process measurements.

The transfer-stage timer ends after this cleanup, so the loading report's
`transfer_ms` now includes reader destruction. A change in that field alone
does not show that STEP conversion became slower. Per-product transfer timing,
`final_document_transfer_ms` and the state/frame readiness endpoints retain
their previous boundaries.

### Deferring repeated edge-regularity work

The earlier per-product `TransferEntity` path called `BeginTransfer`, initialized
the transfer parameters, converted and recorded the product, then called the
reader's `ShapeResult()`. That last operation encodes edge regularity and adds a
temporary top-level shape. The subsequent ordinary STEPCAF root transfer clears
that shape list and calls `ShapeResult()` over the complete root again.

Progressive.6 uses one public empty `TransferList` call for initialization, then
`TransferOne(..., rec=true)` and direct binder access for each detached preview.
The empty list is an allocated sequence with zero elements; its return value of
zero does not indicate an initialization failure. This keeps OCCT's normal
recorded results and shape-fix initialization while leaving edge regularity to
the unchanged final root transfer. The child-product transformation scope still
ends before that final transfer. Curved regression geometry includes smooth
adjacent faces, sharp boundaries, periodic seams and repeated placements, with
final continuity and attributes compared against an ordinary STEPCAF import.

After import, final meshing and joining the preview workers, the background task
publishes `documentReady` with a release/acquire handoff. The UI can start final
mapping at this point. The task then accesses only the source file for cache-key
revalidation and the cache writer's detached packets; it no longer reads or
mutates source labels, geometry or triangulations. Cache failure does not
invalidate a successfully imported model. The document remains in the loading
state until the task and writer have stopped, preserving close/cancel safety.

Final AIS mapping, preview removal and selection activation retain their small
UI work budgets. The loading scheduler suppresses automatic intermediate
refreshes during these batches, leaving the current preview on screen, and
refreshes after final replacement. User navigation redraws remain enabled.
This avoids repeatedly drawing both temporary and exact objects during the
handoff. No geometry, final display quality or selection work is omitted.

### State readiness and rendered-frame readiness

| Report field | Boundary |
| --- | --- |
| `document_ready_ms` | The worker has released all source-document work; final UI mapping may begin. |
| `exact_publication_ms` | The UI starts publishing the finished source hierarchy. |
| `presentation_complete_ms` | Final mapping, preview replacement, selection setup and tree population are complete. |
| `ready_ms` | Presentation is complete and the import/cache worker has stopped. This retains the existing state-readiness meaning. |
| `final_frame_ms` | The first observed redraw of a visible model after presentation completion. Earlier preview frames do not satisfy this condition. |
| `full_frame_ready_ms` | `max(ready_ms, final_frame_ms)` when both were observed; otherwise `null`. |
| `final_frame_status` | `observed`, `not-visible` or `not-observed`. |

The presentation boundary, and `ready_ms` when the worker is already done, are
recorded before requesting the final refresh. This handles the native widget's
synchronous redraw and QOpenGLWidget's deferred paint without adding rendering
time to the existing state-ready clock. If detached cache work lasts longer than
presentation, the final frame can precede `ready_ms`. Hidden views do not block
completion waiting for a visible frame. An unobserved final frame remains `null`,
including when the bounded wait for a visible frame expires; it is not inferred
from an old preview frame. These are application redraw boundaries, not physical
monitor-presentation timestamps.

Remaining cache I/O is included in `ready_ms` if it outlasts presentation.
`bulk_final_mesh_ms` measures the final mesher; `cache_snapshot_ms` is retained for
report compatibility and is zero on the current paths that reuse existing
packets. `progressive_redraws` and `final_progressive_redraws` count only
loading-scheduler refresh requests, excluding user navigation and the
controller's explicit final refresh.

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

Progressive.7 additionally writes `first_model_frame` and `final_model_frame`
using the same observed values and monotonic session clock as the final report.
`import_stage_finished` records completed read, transfer, postprocess and publish
stages. Final meshing emits `final_mesh_started`, a `final_mesh_plan`, per-batch
start/finish records, and `final_mesh_finished`; each root call has its own
`mesh_call_index`. The records include current resident memory where available,
process peak memory, the batch plan and completion/cancellation/failure state.
An exception produces a failed finish record before it propagates. A missing
finish record after abrupt termination remains unfinished work, not a zero time.
An observed first frame in an interrupted run does not establish full readiness
or a committed preview cache. The Windows helper retains this evidence in
`loading-progress.json` even when the final loading report is absent.

For example, `--loading-report first-open.json` produces
`first-open.json.events.jsonl`. Without an explicit report path, every load gets
a unique `loading-<UTC timestamp>-<process id>-<document id>.events.jsonl` next
to `loading-reports/latest-loading.json` in the application's local data
directory, so simultaneous imports do not overwrite each other's diagnostics.
Search messages for `[STEP preview fallback]` or
`[STEP preview skipped empty root]`. A file-wide fallback preserves the standard
import behavior; diagnostics explain its cause rather than weakening unrelated
placement, representation or ownership checks.

## Product timing diagnostics in progressive.6

The progressive STEP reader emits per-product diagnostics to the same immediate
sidecar. The product identifier in these messages is the original STEP file
identifier, accompanied by its ordinal and the expected number of products.

| Message prefix | Meaning |
| --- | --- |
| `[STEP product start]` | The next product is about to enter conversion; includes its ordinal and occurrence count. |
| `[STEP product timing]` | Conversion, copy and publication boundaries for that product, with `transfer_ok`, `has_shape` and `canceled` flags. |
| `[STEP product operation]` | Up to three largest recorded intervals attributed to named OCCT progress scopes for that completed product. |
| `[STEP assembly timing]` | The ordinary final STEPCAF document-transfer duration and resulting root count. |

The product's `transfer_ms` surrounds `TransferOne` and its timing bookkeeping.
`copy_ms` surrounds the detached `BRepBuilderAPI_Copy`. `publish_ms` surrounds
the synchronous preview callback, so it can include the initial mesh, queue
backpressure or the first-frame acknowledgement. These are wall intervals, not
CPU-time counters. The ordinary final transfer, including its edge-regularity
pass and XDE attributes, is separately reported as `final_document_transfer_ms`.
The full loading report's `transfer_ms` includes the partial and final transfer
paths, completion-callback work and destruction of the STEP reader before
meshing. The product and final-document timing intervals end before that reader
destruction. Adding the full-stage field to the per-product or assembly durations
would count work twice; comparing only its value across reader-lifetime changes
would also mix conversion time with cleanup moved into that stage.

`observed_scope_ms` uses **last-named-progress-scope attribution**. An interval is
assigned to the most recent named OCCT progress notification until a new name
arrives or the product finishes. It does not trace entry and exit of the named
C++ function. Unannounced work after that operation returns can remain attributed
to its name. The intervals partition the observed product transfer rather than
summing nested progress scopes, and only the largest three names per product are
logged. Their aggregate is a partial observation, not proof that a particular
function consumed that time. Function-level profiling is needed to make that
attribution.

A `start` without a corresponding timing message identifies unfinished or
interrupted work. It does not establish a zero duration or a completed product.
The Windows helper retains these records separately and, when possible, gives a
lower bound using the last available diagnostic timestamp. It does not infer a
duration from the time at which the summary is generated.

These product messages are part of the progressive STEP reader diagnostics;
they do not require `MAYO_INTERACTION_TRACE_FILE`. Timing bookkeeping, formatting,
application-log delivery and sidecar flushes add work to an instrumented import.
Comparisons must retain that configuration and the full-import boundaries when
interpreting a per-product improvement.

## Version 2 preview cache

Progressive.6 writes the already produced immutable preview packets on a
dedicated writer thread. In the supported early-conversion path,
`cache_content_kind` is `conversion-preview`: it carries the same temporary
geometry and occurrence placements that were available before the final XDE
model. In the fallback display path it is `final-mesh-preview`, using snapshots
that were already needed for display. Both kinds are temporary display data;
the exact source is still imported and meshed normally on every open. Final
appearance and document attributes come from that ordinary import.

The producer and UI share ownership of detached, mesh-only packets. The writer
does not retain source labels or original faces. It serializes one packet at a
time, validates it, writes it to a temporary file and updates the payload hash.
The version 2 product-count/content-kind footer is covered by that hash, allowing
incremental writing without a full-assembly `QByteArray`. The writer can overlap
conversion, meshing and final presentation; its queue can apply backpressure to
producers when serialization falls behind.

The default limits apply to different resources:

| Resource | Default budget |
| --- | --- |
| Waiting packets | 32 MiB estimated bytes and at most 64 queued packets; one larger packet is permitted in an otherwise empty queue. |
| One serialized packet | 256 MiB. |
| Decoded preview packet storage | 512 MiB cumulative estimate. |
| One completed cache file | 1 GiB, including header and footer. |
| Cache directory retention | 4 GiB target, trimmed after a successful commit. |

The 32 MiB queue target is not a process-memory limit. A packet being encoded,
its serialization buffer, producer-held packets, UI objects and allocator
overhead are separate. An oversized packet is checked against the decoded
budget before admission; serialized and cumulative decoded limits are checked
again by the writer. A large assembly can pass the old total-file ceiling
without being retained in one serialization buffer, but a packet or assembly
that exceeds the new limits still skips caching and continues ordinary import.

Commit requires a successful, self-contained import and revalidation of the
complete source/settings key. Source changes or cancellation before commit
discard the temporary file and preserve an older complete entry. Atomic
replacement uses `QSaveFile` with direct-write fallback disabled. Mesh producers
join before the writer is finalized, and the writer joins before the loading
worker publishes completion. A cancellation arriving after the final commit
check can leave a complete valid cache entry; partial payloads are never committed.
Cache failures are recorded without turning a successful CAD import into a
failed one.

Cache reads stream the file for checksum and structural validation, then decode
the complete bounded preview before publishing its first packet. A malformed
late product therefore cannot leak an earlier cached product into the display.
Warm first-frame time includes the source-content hash, cache checksum,
validation, decoding and display work. Version 1 payloads remain readable, but
the cache key includes format/preview settings, application revision and OCCT
version. Format compatibility does not imply a cache hit across revisions.

### Cache diagnostics and report fields

`cache_diagnostic` JSONL events record a phase, stable code, reason, byte count,
limit and preview `product_id` where applicable. That `product_id` identifies a
preview packet and must not be interpreted as the STEP file identifier used by
the product-transfer diagnostics. Common codes are:

| Codes | Interpretation |
| --- | --- |
| `not-found`, `hit`, `saved` | No matching entry, a fully validated read, or a successful atomic commit. |
| `disabled`, `invalid-cache-key`, `empty-preview` | Caching is disabled or no valid reusable input was available. |
| `external-reference-marker`, `external-dependencies` | A source-file key cannot validate the model's external dependencies. |
| `packet-size-limit`, `file-size-limit`, `decoded-size-limit`, `product-count-limit` | A specific cache resource or format limit was exceeded. |
| `source-changed`, `source-open-failed`, `source-read-failed`, `source-revalidation-failed` | Source content could not be validated consistently for reuse. |
| `canceled`, `publication-canceled`, `writer-abandoned`, `import-not-committed`, `import-failed` | Cache work did not reach a completed admissible import/commit. |
| `header-invalid`, `footer-invalid`, `checksum-mismatch`, `payload-invalid`, `invalid-snapshot` | A cache entry or packet failed integrity or structural validation. |
| `directory-unavailable`, `file-open-failed`, `read-failed`, `write-failed`, `commit-failed`, `writer-start-failed`, `writer-error`, `commit-error`, `out-of-memory`, `occt-error` | The reason describes an I/O, allocation or serialization failure; ordinary import remains the fallback. |

The final report exposes `cache_read_code`, `cache_write_code`,
`preview_cache_hit`, `preview_cache_saved`, `cache_format_version` and
`cache_content_kind`. A hit that needs no new write uses
`cache_write_code=not-required-cache-hit`. Cached product/instance/triangle
counts describe only temporary preview data; `exact_instances` describes the
final mapped model.

`cache_file_bytes` and `cache_decoded_bytes` describe the available cache.
`cache_processed_*` and `cache_written_bytes` can retain partial writer statistics
after a skipped or failed write. `cache_peak_queued_bytes` and
`cache_peak_packet_bytes` describe different peaks. `cache_queue_wait_ms` sums
producer waits and can include overlapping waits from multiple producers.
`cache_write_ms` includes serialization, packet validation and file work, while
`cache_writer_lifetime_ms` also includes time waiting for packets or finalization.
`source_hash_ms`, `source_revalidation_ms`, `cache_checksum_ms`,
`cache_validation_ms`, `cache_decode_ms` and `cache_publish_ms` make those costs
visible separately. They overlap other stages and should not all be summed into
a new elapsed-loading estimate.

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
establishes behavior on that public fixture when its gates pass. It does not
establish a speedup for every industrial model or stand in for the pending
progressive.6 measurements.

Regression tests compare early geometry and the final document with an ordinary
STEP import using noncommuting nested rotations/translations, repeated products,
intrinsic product placement, root placement, millimetre/inch/mixed units, names
and colors. They inspect the transfer process to confirm later products remain
unconverted at the first callback and the same product binders and source shapes
survive the final transfer. Additional tests cover detached mesh placement,
infinite-surface exclusion, final camera bounds, cancellation and external-file
fallback.

Progressive.6 regression coverage adds final edge-regularity equivalence on
curved/seamed geometry, actual renderer invocation counts and computed-view
refresh behavior, concurrent cache producers, a synthetic cache larger than the
previous 128 MiB ceiling, source-change/cancellation cleanup, bounded-budget
diagnostics and version 1 reading. A message-lifetime regression covers concurrent
diagnostics and reentrant log clearing. The independent
`tests/test_measure_windows_interaction.ps1` checks summary arithmetic, frame
deduplication, incomplete product logs, old-format availability and cold/warm
sample admission using synthetic data without launching a CAD import.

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

## Measuring a private model on the user's Windows machine

The portable package includes `Measure-Mayo.ps1`, built from
`scripts/measure-windows-interaction.ps1`. It runs on Windows PowerShell 5.1 or
PowerShell 7 and reads the original model in place. Results and separate preview
caches remain in a new local `Documents/MayoMeasurements/<timestamp>-<pid>`
directory, or the new directory supplied with `-OutputDirectory`. The script
contains no upload or network operation and does not copy the source STEP.

Use `LoadOnly` for an end-to-end loading comparison without user input:

```powershell
.\Measure-Mayo.ps1 -ModelPath 'D:\models\assembly.step' -Mode LoadOnly -Runs 3 `
    -BaselinePath 'D:\mayo-previous\mayo.exe' -DisplayMode 'Shaded with edges'
```

`-MayoPath` optionally selects the current executable; by default it is the
`mayo.exe` next to the packaged script. `-BaselinePath` accepts an executable or
its directory. `-Runs` defaults to one and accepts one through ten. When two
versions are supplied, their order reverses on alternate rounds. By default,
every process receives a fresh preview-cache directory, the normal
progressive-loading setting and automatic preview workers. Operating-system file
caches are not cleared.
Keep both windows on the same monitor, at the same size, using the same display
and navigation settings. `-DisplayMode` records the operator's chosen setting;
it does not silently change or programmatically verify the application's mode.

The helper retains raw loading reports, logs, executable hashes/build metadata,
CPU/GPU information and a source-size/last-write-time check. It computes loading
medians only from successfully completed runs. A ready-time percentage is
provided only in `LoadOnly` mode when both versions have valid samples and the
source size/timestamp did not change. A single run is an observation, not a
statistically stable performance estimate.

### Optional warm reopen

Add `-WarmReopen` to request a second process immediately after each cold run:

```powershell
.\Measure-Mayo.ps1 -ModelPath 'D:\models\assembly.step' -Mode LoadOnly -Runs 3 `
    -WarmReopen -DisplayMode 'Shaded with edges'
```

The second process uses exactly the same preview-cache directory as that
version's preceding cold run, and writes reports into a separate `*-warm`
directory. Different versions and rounds retain independent caches. The option
also works with `Interactive`; each process remains open for actual user input
until the user closes it.

The top-level `loading_medians` remain cold-only. `warm_loading_medians` admit
only successful complete reopens that explicitly report `preview_cache_hit=true`
(the helper also accepts the `cache_hit` alias when present).
`warm_reopen_pairs` retain each cold and warm first-frame/ready time, process
result and cache-hit status. A miss, failed import or missing cache-hit field
remains visible in the raw results and is excluded from warm-cache medians.
Retaining a directory alone is not evidence of a cache hit. Both phases still
perform the ordinary exact import; the warm measurement describes earlier
temporary display plus the normal final-model work.

`first_frame_ms`, `ready_ms`, `final_frame_ms` and `full_frame_ready_ms` are kept
as separate metrics when the executable supports them. Missing fields from an
older executable remain unavailable. The existing loading comparison continues
to compare cold `ready_ms`; new frame fields do not silently change its boundary.

### Interactive and diagnostic summaries

Use a separate interactive run to observe the actual user's input:

```powershell
.\Measure-Mayo.ps1 -ModelPath 'D:\models\assembly.step' -Mode Interactive `
    -DisplayMode 'Shaded with edges'
```

Rotate and zoom while previews are loading, including navigation-cube actions.
After the script announces complete-model readiness, repeat rotation/zoom and
click at least ten different visible parts, checking tree positioning and
highlighting. Close Mayo to finish the sample. The per-run
`interaction-summary.csv` reports counts, P50/median, nearest-rank P95 and maximum
latency by loading/ready phase, action and endpoint. **P50 is the arithmetic
median**: the middle sorted value for an odd count, or the mean of the two middle
values for an even count. `p50_ms` and the existing `median_ms` are identical.
**P95 uses nearest rank**, taking the one-based sorted value at
`ceil(0.95 * sample_count)`. Small sample counts remain visible. Loading times
observed during this manual work are not presented as a controlled comparison.

When the corresponding records are available, each run also writes:

| File | Contents |
| --- | --- |
| `step-hotspots.json` | Complete product records, separately retained unfinished products, top transfer/copy/publication products, observed progress-scope aggregates and final assembly timings. |
| `step-products.csv` | One flat record per product, preserving absent durations and completion flags. |
| `step-operations.csv` | Logged progress-scope observations with their product identifiers. |
| `redraw-summary.csv` | Actual OCCT redraw duration by loading/ready phase and rendering settings, with one sample per identified frame. |
| `action-redraw-summary.csv` | Those redraw durations associated with a navigation action, plus the number of input samples completing at the frames. |

The hotspot parser prefers the immediate diagnostic sidecar and can fall back to
plain process-log messages, marking the lack of an event clock in that fallback.
Malformed JSONL lines and unrecognized timing messages are counted. The JSON
keeps timing-boundary explanations with the data, including the limitations of
progress-scope attribution and unfinished products. Unsupported older logs are
marked unavailable, without fabricated durations.

Redraw summaries deduplicate `document_id + redraw_index`. A Qt paint can satisfy
several input tokens; each token still contributes its own input-to-frame latency,
while that redraw contributes once to the frame-duration summary. Action groups
deduplicate within each action; a frame shared by different actions may appear
in both groups, so group counts should not be summed as a total frame count.
Standalone `redraw_completed` records supply the frame's phase and include
frames with no input. Identified `frame_rendered` metrics provide a fallback
when a standalone record is absent, with that limitation explicitly reported.

### Optional interaction trace and timing boundaries

`MAYO_INTERACTION_TRACE_FILE=<local JSONL path>` enables the instrumentation
before process startup; the interactive script sets it for its child process.
Without the variable, normal input handling does not write traces, schedule
trace timers or install trace paint filters. The feature is also usable directly
on other supported platforms for local investigation.

Each real Qt input dispatch receives a sequence number, document ID,
loading/ready phase, action and viewport dimensions/device-pixel ratio. An RAII
scope keeps synchronous view-selection and tree callbacks associated with that
specific input. The trace distinguishes:

- `input_handled`: the Qt input handler has returned.
- `frame_rendered`: OCCT has completed the next redraw for that viewport.
- `redraw_completed`: one explicit `Redraw()` or camera-dependent `Update()` has
  returned; records `redraw_index` and `redraw_ms` independently of input tokens.
- `tree_synchronized`: the target row was located and tree selection/scroll state
  was updated logically.
- `tree_paint_processed`: a queued callback after the tree viewport's actual Qt
  Paint handler; the pre-paint event-filter entry is not used as completion.
- `tree_paint_not_required`: the target already had the required visual state;
  no new paint completion is invented.

These clocks begin at application input dispatch. They exclude operating-system
input delivery and physical monitor presentation; OCCT redraw completion is not
a GPU/display fence. The tree paint callback can include intervening event-loop
work. Those boundaries are recorded in the trace header and must be retained in
any reported latency claims.

`redraw_ms` measures the explicit OCCT rendering call. Input-to-frame latency
also includes queueing and other work before the frame callback. Redraw records
retain the widget backend, computed-mode flag, MSAA samples, resolution scale and
displayed-structure count. The first record for a view also includes OCCT's
graphics-device information. A displayed-structure count is a renderer metric,
not the final assembly occurrence count. These fields allow like-for-like
comparisons without reducing model quality or altering the user's settings.

Tracing adds file-write and event-recording work. The `LoadOnly` helper leaves
interaction tracing disabled; interactive measurements describe the instrumented
run and should be compared only against an equivalently instrumented baseline.

Only explicit rotation, zoom, window zoom, pan and cube-rotation actions enter
the script's frame-latency summaries. Generic navigation events and generic
view-click frames are excluded, because a click that produces no redraw could
otherwise be paired with a later unrelated frame. Selection-to-tree summaries
require `matched == true`; misses and absent callbacks do not become zero-ms
successes. Trace retention is bounded to 2,048 inputs, and an unobserved frame
evicted at that bound is marked explicitly.
The helper separately counts unmatched tree events and lists `endpoint_coverage`
for loading rotation/zoom, ready rotation and matched click-to-tree endpoints.
Missing endpoints remain `not-measured`, even when other actions have samples.
In particular, a row which is still being populated can produce an unmatched
click event; its later asynchronous appearance is not mislabeled as a measured
click-to-tree completion.

Previous releases such as progressive.3 do not provide this interaction trace.
Their missing measurements are labeled unavailable. The helper never infers an
interaction improvement percentage from a new-version-only trace or substitutes
the public 512-instance fixture for measurements of the private industrial
model. Comparing interactive results requires both versions to expose the same
endpoint and the operator to reproduce the same actions and display conditions.
