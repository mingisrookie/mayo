/****************************************************************************
** Copyright (c) 2026, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#pragma once

#include "brep_meshing.h"
#include "../base/mesh_preview.h"

#include <gsl/span>
#include <cstddef>
#include <functional>

class TDF_Label;

namespace Mayo {

class TaskProgress;

struct ProgressiveMesh {
    enum class Result { Completed, Aborted };
    // Called on the worker thread. Returning false requests an immediate stop.
    // The callback may block to apply backpressure; it owns the moved snapshot.
    using Publish = std::function<bool(MeshPreview&&)>;
    using IsCanceled = std::function<bool()>;

    enum class FinalMeshStrategy { TopologyBatches, WholeRootRelative };
    enum class FinalMeshPhase { PlanReady, BatchStarted, BatchFinished };

    // Synchronous, worker-thread diagnostics. No source shape or label escapes
    // through this value. Callbacks may retain a copy; exceptions are ignored.
    struct FinalMeshEvent {
        FinalMeshPhase phase = FinalMeshPhase::PlanReady;
        FinalMeshStrategy strategy = FinalMeshStrategy::TopologyBatches;
        bool topologyCountsAvailable = false;
        // Match OCCT's geometric face/edge discovery: face identity disregards
        // top placement and orientation; edges in faces retain placement,
        // while independent edges have their location reset by OCCT.
        std::size_t uniqueFaces = 0;
        std::size_t uniqueEdges = 0;
        std::size_t components = 0;
        std::size_t maxComponentFaces = 0;
        std::size_t maxComponentEdges = 0;
        std::size_t batchCount = 0;
        std::size_t batchIndex = 0; // One-based for batch events, zero for plan.
        std::size_t batchFaces = 0;
        std::size_t batchEdges = 0;
        // PlanReady: topology planning time. BatchStarted: zero.
        // BatchFinished: temporary batch compound preparation plus complete
        // mesher construction, execution and destruction (including failures).
        double elapsedMs = 0;
        bool aborted = false;
        bool failed = false;
    };

    struct FinalMeshSettings {
        // Soft budgets: a connected component is never split. An oversized
        // component occupies its own batch. Zero is treated as one.
        std::size_t faceBudget = 2048;
        std::size_t edgeBudget = 8192;
        std::function<void(const FinalMeshEvent&)> observer;
    };

    // Ignores unbounded unmeshed faces and non-finite contributions, consistently
    // with the existing display protection for imported infinite STEP surfaces.
    static Bnd_Box finiteBounds(const TopoDS_Shape& shape);

    // Tessellate an exclusively owned, detached geometry copy supplied during
    // STEP transfer. The early mesh uses a fixed coarse display quality; final
    // XDE meshing still uses the user's unchanged full-root quality settings.
    // Intrinsic shape placement is baked into the mesh faces, and occurrence
    // locations remain separate. No geometry from this copy reaches the UI.
    // Product worker pools pass nullptr progress and inParallel=false to avoid
    // sharing progress state or nesting OCCT's own face-level parallelism.
    static MeshPreview computeDetached(
        const TopoDS_Shape& shape,
        gsl::span<const TopLoc_Location> instances,
        TaskProgress* progress,
        const IsCanceled& isCanceled = {},
        bool inParallel = true
    );

    // Requires exclusive ownership of the source XDE document for the duration
    // of the call. The UI may only consume published detached snapshots until
    // all document post-processing has finished.
    // Each product definition is meshed once for all its occurrences. Relative
    // quality settings use the original full-root tolerance, not a new tighter
    // tolerance for each small component. Wire-only geometry is still meshed as
    // before but has no shaded preview and appears in the final presentation.
    static Result compute(
        const TDF_Label& labelEntity,
        const BRepMeshingOptions& options,
        TaskProgress* progress,
        const Publish& publish,
        const IsCanceled& isCanceled = {}
    );

    // Mesh the final source model in sequential batches of independent topology
    // components. Shared underlying faces/edges/vertices stay in one component,
    // and every batch uses the parameters computed once from the original root.
    // A Relative setting retains the original single-operation path. Unbounded
    // unmeshed faces are excluded without removing them from the source document;
    // independent wire/edge geometry keeps its ordinary meshing behavior. Group
    // construction does not collect presentation styles or assembly instances.
    static Result computeFinal(
        const TDF_Label& labelEntity,
        const BRepMeshingOptions& options,
        TaskProgress* progress,
        const IsCanceled& isCanceled = {},
        const FinalMeshSettings* execution = nullptr
    );

    // Build detached, styled snapshots of geometry already meshed at its final
    // quality. This never invokes a mesher or changes source triangulations.
    // Use after one whole-root mesh when conversion previews have already been
    // shown, avoiding a separate mesher invocation for every product merely to
    // populate the preview cache. Source ownership requirements match compute().
    static Result snapshotMeshed(
        const TDF_Label& labelEntity,
        TaskProgress* progress,
        const Publish& publish,
        const IsCanceled& isCanceled = {}
    );
};

} // namespace Mayo
