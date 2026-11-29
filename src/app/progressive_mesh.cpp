/****************************************************************************
** Copyright (c) 2026, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#include "progressive_mesh.h"

#include "../base/brep_utils.h"
#include "../base/caf_utils.h"
#include "../base/task_progress.h"
#include "../base/xcaf.h"

#include <BRepBndLib.hxx>
#include <BRepTools.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <Poly_Triangulation.hxx>
#include <Precision.hxx>
#include <StdPrs_ToolTriangulatedShape.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Iterator.hxx>
#include <XCAFDoc_DocumentTool.hxx>
#include <XCAFPrs.hxx>
#include <XCAFPrs_IndexedDataMapOfShapeStyle.hxx>
#if OCC_VERSION_HEX >= 0x070500
#  include <XCAFDoc_VisMaterialTool.hxx>
#endif

#include <algorithm>
#include <cmath>
#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace Mayo {

namespace {

using OptionalColor = std::optional<Quantity_ColorRGBA>;

bool isUnboundedUnmeshedFace(const TopoDS_Face& face)
{
    if (TopExp_Explorer(face, TopAbs_WIRE).More() || BRep_Tool::Surface(face).IsNull())
        return false;

    TopLoc_Location location;
    const auto& mesh = BRep_Tool::Triangulation(face, location);
    if (mesh && mesh->NbTriangles() > 0)
        return false;

    double uMin, uMax, vMin, vMax;
    BRepTools::UVBounds(face, uMin, uMax, vMin, vMax);
    return Precision::IsInfinite(uMin) || Precision::IsInfinite(uMax)
            || Precision::IsInfinite(vMin) || Precision::IsInfinite(vMax);
}

void appendFiniteMeshSubshapes(
        const TopoDS_Shape& shape, TopoDS_Compound& compound,
        const std::function<bool()>& isCanceled)
{
    if (shape.IsNull() || isCanceled())
        return;

    if (shape.ShapeType() < TopAbs_FACE) {
        for (TopoDS_Iterator it(shape); it.More() && !isCanceled(); it.Next())
            appendFiniteMeshSubshapes(it.Value(), compound, isCanceled);
        return;
    }

    if (shape.ShapeType() == TopAbs_FACE && isUnboundedUnmeshedFace(TopoDS::Face(shape)))
        return;

    // Keep complete finite faces (and their shared edges), plus any independent
    // wires/edges reached outside faces. Adding a source subshape to this local
    // compound does not edit its topology or remove it from the source root.
    BRep_Builder().Add(compound, shape);
}

TopoDS_Shape finiteMeshShape(const TopoDS_Shape& shape, const std::function<bool()>& isCanceled)
{
    bool needsFiltering = false;
    for (TopExp_Explorer it(shape, TopAbs_FACE); it.More() && !isCanceled(); it.Next()) {
        if (isUnboundedUnmeshedFace(TopoDS::Face(it.Current()))) {
            needsFiltering = true;
            break;
        }
    }
    if (!needsFiltering)
        return shape;

    TopoDS_Compound compound;
    BRep_Builder().MakeCompound(compound);
    appendFiniteMeshSubshapes(shape, compound, isCanceled);
    return compound;
}

void addFiniteBounds(const TopoDS_Shape& shape, Bnd_Box& bounds)
{
    if (shape.IsNull())
        return;

    if (shape.ShapeType() < TopAbs_FACE) {
        for (TopoDS_Iterator it(shape); it.More(); it.Next())
            addFiniteBounds(it.Value(), bounds);

        return;
    }

    if (shape.ShapeType() == TopAbs_FACE && isUnboundedUnmeshedFace(TopoDS::Face(shape)))
        return;

    Bnd_Box box;
    BRepBndLib::Add(shape, box, false);
    if (box.IsVoid())
        return;

    if (box.IsOpen()) {
        if (!box.HasFinitePart())
            return;

        box = box.FinitePart();
    }

    double xMin, yMin, zMin, xMax, yMax, zMax;
    box.Get(xMin, yMin, zMin, xMax, yMax, zMax);
    for (double value : { xMin, yMin, zMin, xMax, yMax, zMax }) {
        if (!std::isfinite(value) || Precision::IsInfinite(value))
            return;
    }

    bounds.Add(box);
}

OptionalColor labelColor(const TDF_Label& label)
{
    const auto colorTool = XCAFDoc_DocumentTool::ColorTool(label);
    Quantity_ColorRGBA color;
    if (colorTool->IsColorByLayer(label)) {
        const auto layerTool = XCAFDoc_DocumentTool::LayerTool(label);
        TDF_LabelSequence layers;
        layerTool->GetLayers(label, layers);
        if (layers.Length() == 1 && colorTool->GetColor(layers.First(), XCAFDoc_ColorGen, color))
            return color;
    }

    if (colorTool->GetColor(label, XCAFDoc_ColorSurf, color)
            || colorTool->GetColor(label, XCAFDoc_ColorGen, color))
    {
        return color;
    }

#if OCC_VERSION_HEX >= 0x070500
    const auto material = XCAFDoc_DocumentTool::VisMaterialTool(label)->GetShapeMaterial(label);
    if (material && !material->IsEmpty())
        return material->BaseColor();
#endif

    return {};
}

OptionalColor styleColor(const XCAFPrs_Style& style)
{
    if (style.IsSetColorSurf())
        return style.GetColorSurfRGBA();

#if OCC_VERSION_HEX >= 0x070500
    if (style.Material() && !style.Material()->IsEmpty())
        return style.Material()->BaseColor();
#endif

    return {};
}

bool labelVisible(const TDF_Label& label)
{
    if (!XCAFDoc_ColorTool::IsVisible(label))
        return false;

    const auto layerTool = XCAFDoc_DocumentTool::LayerTool(label);
    TDF_LabelSequence layers;
    layerTool->GetLayers(label, layers);
    if (layers.IsEmpty())
        return true;

    for (const TDF_Label& layer : layers) {
        if (layerTool->IsVisible(layer))
            return true;
    }

    return false;
}

struct ShapeHasher {
    std::size_t operator()(const TopoDS_Shape& shape) const { return BRepUtils::hashCode(shape); }
};

struct ShapeEqual {
    bool operator()(const TopoDS_Shape& lhs, const TopoDS_Shape& rhs) const
    {
        return lhs.IsEqual(rhs);
    }
};

struct Product {
    TDF_Label label;
    TopoDS_Shape shape;
    // Location of this shape in the label's stored shape, including its top
    // placement. Used only to convert the style map into product coordinates.
    TopLoc_Location styleLocation;
    std::shared_ptr<const XCAFPrs_IndexedDataMapOfShapeStyle> styles;
    std::vector<TopLoc_Location> componentLocations;
    std::vector<MeshPreview::Instance> instances;
};

// Expand plain compounds as well as XDE assemblies. A compound can contain many
// solids even when the importer has produced only one XDE simple-shape label.
bool collectCompoundParts(
        const TopoDS_Shape& shape,
        const TDF_Label& label,
        const TopLoc_Location& labelLocation,
        const std::shared_ptr<const XCAFPrs_IndexedDataMapOfShapeStyle>& styles,
        std::vector<Product>& products,
        std::vector<std::size_t>& indices,
        std::unordered_map<TopoDS_Shape, std::size_t, ShapeHasher, ShapeEqual>& mapPart,
        const std::function<bool()>& isCanceled)
{
    if (isCanceled())
        return false;

    if (shape.IsNull())
        return true;

    if (shape.ShapeType() == TopAbs_COMPOUND) {
        for (TopoDS_Iterator it(shape); it.More(); it.Next()) {
            if (!collectCompoundParts(it.Value(), label, labelLocation, styles, products, indices, mapPart, isCanceled))
                return false;
        }

        return true;
    }

    TopoDS_Shape localShape = shape;
    localShape.Location(TopLoc_Location());
    const auto found = mapPart.find(localShape);
    if (found != mapPart.end()) {
        products[found->second].componentLocations.push_back(shape.Location());
        return true;
    }

    Product product;
    product.label = label;
    product.shape = localShape;
    product.styleLocation = labelLocation * shape.Location();
    product.styles = styles;
    product.componentLocations.push_back(shape.Location());
    const std::size_t index = products.size();
    products.push_back(std::move(product));
    indices.push_back(index);
    mapPart.emplace(localShape, index);
    return true;
}

// No labels are retained in a published snapshot. All traversal/style extraction
// below happens while the worker still owns the complete source document.
class ProductCollector {
public:
    explicit ProductCollector(const std::function<bool()>& isCanceled)
        : m_isCanceled(isCanceled)
    {
    }

    bool collect(const TDF_Label& label)
    {
        return this->visit(label, {}, {}, true);
    }

    std::vector<Product> products;

private:
    bool visit(
            const TDF_Label& label, const TopLoc_Location& parentLocation,
            OptionalColor occurrenceColor, bool visible)
    {
        if (m_isCanceled())
            return false;

        if (label.IsNull())
            return true;

        if (std::find(m_path.begin(), m_path.end(), label) != m_path.end())
            throw std::runtime_error("Cyclic XDE assembly cannot be loaded progressively");

        m_path.push_back(label);
        const TopLoc_Location location = parentLocation * XCaf::shapeReferenceLocation(label);
        visible = visible && labelVisible(label);

        bool completed = true;
        if (XCaf::isShapeReference(label)) {
            if (const auto color = labelColor(label))
                occurrenceColor = color;

            completed = this->visit(XCaf::shapeReferred(label), location, occurrenceColor, visible);
        }
        else if (XCaf::isShapeAssembly(label)) {
            if (const auto color = labelColor(label))
                occurrenceColor = color;

            for (const TDF_Label& component : XCaf::shapeComponents(label)) {
                if (!this->visit(component, location, occurrenceColor, visible)) {
                    completed = false;
                    break;
                }
            }
        }
        else if (XCaf::isShape(label)) {
            auto found = m_labelProducts.find(label);
            if (found == m_labelProducts.end()) {
                std::vector<std::size_t> indices;
                TopoDS_Shape shape = XCaf::shape(label);
                const TopLoc_Location labelLocation = shape.Location();
                shape.Location(TopLoc_Location());
                auto styles = std::make_shared<XCAFPrs_IndexedDataMapOfShapeStyle>();
                XCAFPrs::CollectStyleSettings(label, {}, *styles);
                std::unordered_map<TopoDS_Shape, std::size_t, ShapeHasher, ShapeEqual> mapPart;
                if (!collectCompoundParts(shape, label, labelLocation, styles, products, indices, mapPart, m_isCanceled)) {
                    m_path.pop_back();
                    return false;
                }
                found = m_labelProducts.emplace(label, std::move(indices)).first;
            }

            if (visible) {
                for (const std::size_t index : found->second) {
                    auto& product = products[index];
                    for (const TopLoc_Location& componentLocation : product.componentLocations)
                        product.instances.push_back({ location * componentLocation, occurrenceColor });
                }
            }
        }

        m_path.pop_back();
        return completed;
    }

    const std::function<bool()>& m_isCanceled;
    std::vector<TDF_Label> m_path;
    std::unordered_map<TDF_Label, std::vector<std::size_t>> m_labelProducts;
};

void appendSnapshotFaces(
        const TopoDS_Shape& shape,
        const XCAFPrs_IndexedDataMapOfShapeStyle& styles,
        const TopLoc_Location& styleLocation,
        OptionalColor inheritedColor,
        bool visible,
        TopoDS_Compound& compound,
        MeshPreview& preview,
        const std::function<bool()>& isCanceled)
{
    if (isCanceled())
        return;

    const int styleIndex = styles.FindIndex(shape.Moved(styleLocation));
    if (styleIndex != 0) {
        const auto& style = styles.FindFromIndex(styleIndex);
        visible = visible && style.IsVisible();
        if (const auto color = styleColor(style))
            inheritedColor = color;
    }

    if (!visible)
        return;

    if (shape.ShapeType() != TopAbs_FACE) {
        for (TopoDS_Iterator it(shape); it.More() && !isCanceled(); it.Next())
            appendSnapshotFaces(it.Value(), styles, styleLocation, inheritedColor, visible, compound, preview, isCanceled);

        return;
    }

    const TopoDS_Face& sourceFace = TopoDS::Face(shape);
    TopLoc_Location meshLocation;
    const auto& sourceMesh = BRep_Tool::Triangulation(sourceFace, meshLocation);
    if (!sourceMesh || sourceMesh->NbTriangles() == 0 || sourceMesh->NbNodes() == 0)
        return;

    const auto mesh = sourceMesh->Copy();
    // Fill normals on the worker, using the original analytic surface. The
    // mesh-only display can then shade smoothly without touching source geometry
    // or lazily mutating the published triangle data on the UI thread.
    StdPrs_ToolTriangulatedShape::ComputeNormals(sourceFace, mesh);
    TopoDS_Face face = BRepUtils::makeFace(mesh);
    face.Location(meshLocation);
    face.Orientation(sourceFace.Orientation());
    BRep_Builder().Add(compound, face);
    if (inheritedColor && (!preview.color || *inheritedColor != *preview.color))
        preview.faceStyles.push_back({ face, *inheritedColor });

    preview.triangleCount += static_cast<std::size_t>(mesh->NbTriangles());
    const std::size_t nodeSize = 3 * sizeof(double)
            + (mesh->HasUVNodes() ? 2 * sizeof(double) : 0)
            + (mesh->HasNormals() ? 3 * sizeof(float) : 0);
    preview.estimatedBytes += static_cast<std::size_t>(mesh->NbNodes()) * nodeSize
            + static_cast<std::size_t>(mesh->NbTriangles()) * 3 * sizeof(int)
            + sizeof(TopoDS_Face) + 256;
}

MeshPreview snapshotProduct(
        const Product& product, std::uint64_t id, const Bnd_Box& rootBounds,
        const std::function<bool()>& isCanceled)
{
    MeshPreview preview;
    preview.productId = id;
    preview.rootBounds = rootBounds;
    preview.color = labelColor(product.label);
    preview.instances = product.instances;

    const auto& styles = *product.styles;
    const int rootStyleIndex = styles.FindIndex(product.shape.Moved(product.styleLocation));
    if (rootStyleIndex != 0) {
        if (const auto color = styleColor(styles.FindFromIndex(rootStyleIndex)))
            preview.color = color;
    }

    TopoDS_Compound compound;
    BRep_Builder().MakeCompound(compound);
    appendSnapshotFaces(product.shape, styles, product.styleLocation, preview.color, true, compound, preview, isCanceled);
    if (preview.triangleCount != 0)
        preview.shape = compound;

    preview.estimatedBytes += sizeof(MeshPreview)
            + preview.faceStyles.size() * sizeof(MeshPreview::FaceStyle)
            + preview.instances.size() * sizeof(MeshPreview::Instance);
    return preview;
}

ProgressiveMesh::Result processProducts(
        const TDF_Label& labelEntity,
        const BRepMeshingOptions* options,
        TaskProgress* progress,
        const ProgressiveMesh::Publish& publish,
        const ProgressiveMesh::IsCanceled& isCanceled)
{
    using Result = ProgressiveMesh::Result;
    const std::function<bool()> canceled = [&] {
        return TaskProgress::isAbortRequested(progress) || (isCanceled && isCanceled());
    };
    if (canceled())
        return Result::Aborted;

    if (labelEntity.IsNull() || !XCaf::isShape(labelEntity))
        return Result::Completed;

    const TopoDS_Shape rootShape = XCaf::shape(labelEntity);
    OccBRepMeshParameters parameters;
    if (options)
        parameters = BRepMeshingUtils::parameters(rootShape, *options);
    const Bnd_Box rootBounds = ProgressiveMesh::finiteBounds(rootShape);
    ProductCollector collector(canceled);
    if (!collector.collect(labelEntity))
        return Result::Aborted;

    const double portion = collector.products.empty() ? 100. : 100. / collector.products.size();
    for (std::size_t index = 0; index < collector.products.size(); ++index) {
        if (canceled())
            return Result::Aborted;

        const Product& product = collector.products[index];
        TaskProgress partProgress(progress, portion);
        if (options) {
            // The same protection applies when an unbounded face is nested
            // inside a shell rather than stored as a standalone product.
            const TopoDS_Shape meshShape = finiteMeshShape(product.shape, canceled);
            BRepMeshingUtils::compute(meshShape, parameters, &partProgress, canceled);
            if (canceled())
                return Result::Aborted;
        }

        if (!publish || product.instances.empty())
            continue;

        MeshPreview preview = snapshotProduct(product, index + 1, rootBounds, canceled);
        if (canceled())
            return Result::Aborted;

        if (!preview.shape.IsNull() && !publish(std::move(preview)))
            return Result::Aborted;
    }

    return canceled() ? Result::Aborted : Result::Completed;
}

} // namespace

Bnd_Box ProgressiveMesh::finiteBounds(const TopoDS_Shape& shape)
{
    Bnd_Box bounds;
    addFiniteBounds(shape, bounds);
    return bounds;
}

MeshPreview ProgressiveMesh::computeDetached(
        const TopoDS_Shape& shape,
        gsl::span<const TopLoc_Location> instances,
        TaskProgress* progress,
        const IsCanceled& isCanceled,
        bool inParallel)
{
    MeshPreview preview;
    const std::function<bool()> canceled = [&] {
        return TaskProgress::isAbortRequested(progress) || (isCanceled && isCanceled());
    };
    if (shape.IsNull() || instances.empty() || canceled())
        return preview;

    if (shape.ShapeType() == TopAbs_FACE && isUnboundedUnmeshedFace(TopoDS::Face(shape)))
        return preview;

    TopoDS_Shape meshShape = shape;
    bool hasUnboundedFace = false;
    for (TopExp_Explorer it(shape, TopAbs_FACE); it.More() && !canceled(); it.Next())
        hasUnboundedFace = hasUnboundedFace || isUnboundedUnmeshedFace(TopoDS::Face(it.Current()));
    if (hasUnboundedFace) {
        // A single STEP product may contain both solids and boundaryless
        // surfaces. Tessellate only its finite faces; meshing the original
        // compound could send an infinite parameter domain to BRepMesh.
        TopoDS_Compound finiteFaces;
        BRep_Builder builder;
        builder.MakeCompound(finiteFaces);
        for (TopExp_Explorer it(shape, TopAbs_FACE); it.More() && !canceled(); it.Next()) {
            if (!isUnboundedUnmeshedFace(TopoDS::Face(it.Current())))
                builder.Add(finiteFaces, it.Current());
        }
        meshShape = finiteFaces;
    }
    if (canceled())
        return {};

    BRepMeshingOptions previewOptions;
    previewOptions.quality = BRepMeshingOptions::Quality::VeryCoarse;
    OccBRepMeshParameters parameters = BRepMeshingUtils::parameters(meshShape, previewOptions);
    parameters.InParallel = inParallel;
    BRepMeshingUtils::compute(meshShape, parameters, progress, canceled);
    if (canceled())
        return {};

    for (const TopLoc_Location& location : instances) {
        preview.instances.push_back({ location, {} });
        preview.rootBounds.Add(finiteBounds(shape.Moved(location)));
    }

    TopoDS_Compound compound;
    BRep_Builder().MakeCompound(compound);
    const XCAFPrs_IndexedDataMapOfShapeStyle noStyles;
    appendSnapshotFaces(shape, noStyles, {}, {}, true, compound, preview, canceled);
    if (canceled())
        return {};
    if (preview.triangleCount != 0)
        preview.shape = compound;
    preview.estimatedBytes += sizeof(MeshPreview)
            + preview.instances.size() * sizeof(MeshPreview::Instance);
    return preview;
}

ProgressiveMesh::Result ProgressiveMesh::compute(
        const TDF_Label& labelEntity,
        const BRepMeshingOptions& options,
        TaskProgress* progress,
        const Publish& publish,
        const IsCanceled& isCanceled)
{
    return processProducts(labelEntity, &options, progress, publish, isCanceled);
}

ProgressiveMesh::Result ProgressiveMesh::snapshotMeshed(
        const TDF_Label& labelEntity,
        TaskProgress* progress,
        const Publish& publish,
        const IsCanceled& isCanceled)
{
    return processProducts(labelEntity, nullptr, progress, publish, isCanceled);
}

ProgressiveMesh::Result ProgressiveMesh::computeFinal(
        const TDF_Label& labelEntity,
        const BRepMeshingOptions& options,
        TaskProgress* progress,
        const IsCanceled& isCanceled)
{
    const std::function<bool()> canceled = [&] {
        return TaskProgress::isAbortRequested(progress) || (isCanceled && isCanceled());
    };
    if (canceled())
        return Result::Aborted;
    if (labelEntity.IsNull() || !XCaf::isShape(labelEntity))
        return Result::Completed;

    const TopoDS_Shape rootShape = XCaf::shape(labelEntity);
    const OccBRepMeshParameters parameters = BRepMeshingUtils::parameters(rootShape, options);
    const TopoDS_Shape meshShape = finiteMeshShape(rootShape, canceled);
    if (canceled())
        return Result::Aborted;
    BRepMeshingUtils::compute(meshShape, parameters, progress, canceled);
    return canceled() ? Result::Aborted : Result::Completed;
}

} // namespace Mayo
