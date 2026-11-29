/****************************************************************************
** Copyright (c) 2026, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#pragma once

#include "brep_meshing.h"
#include "../base/mesh_preview.h"

#include <gsl/span>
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

    // Mesh the final source model in one OCCT operation. The original root
    // determines the user's quality parameters. Unbounded unmeshed faces are
    // excluded from the operation without removing them from the document;
    // independent wire/edge geometry keeps its ordinary meshing behavior.
    static Result computeFinal(
        const TDF_Label& labelEntity,
        const BRepMeshingOptions& options,
        TaskProgress* progress,
        const IsCanceled& isCanceled = {}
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
