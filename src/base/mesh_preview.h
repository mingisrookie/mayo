/****************************************************************************
** Copyright (c) 2026, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#pragma once

#include <Bnd_Box.hxx>
#include <Quantity_ColorRGBA.hxx>
#include <TopLoc_Location.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace Mayo {

// A self-contained display snapshot. Nothing in this object refers to the XDE
// document or its mutable BRep topology. Its mesh-only faces and triangulations
// are newly allocated before publication; consumers must treat them as immutable.
struct MeshPreview {
    struct FaceStyle {
        // A face belonging to the detached `shape`, never a source-document face.
        TopoDS_Face face;
        Quantity_ColorRGBA color;
    };

    struct Instance {
        // Transform from product-local preview coordinates to document coordinates.
        // Includes every assembly/reference and product placement exactly once.
        // The preview compound has no top-level location; face locations only
        // describe geometry *within* the product.
        TopLoc_Location location;
        std::optional<Quantity_ColorRGBA> color;
    };

    // Sequential identifier within one ProgressiveMesh::compute() invocation.
    // A caller combining roots/documents can replace it with a run-scoped ID.
    std::uint64_t productId = 0;
    TopoDS_Shape shape;
    std::optional<Quantity_ColorRGBA> color;
    std::vector<FaceStyle> faceStyles;
    std::vector<Instance> instances;

    // Finite display bounds. During STEP conversion these cover this product's
    // occurrences; snapshots made after XDE transfer use the complete root bounds.
    Bnd_Box rootBounds;
    std::size_t triangleCount = 0;
    // Approximate retained CPU memory, useful for bounded queues/cache admission.
    std::size_t estimatedBytes = 0;
};

} // namespace Mayo
