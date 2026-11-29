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
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_MapOfShape.hxx>
#include <XCAFDoc_DocumentTool.hxx>
#include <XCAFPrs.hxx>
#include <XCAFPrs_IndexedDataMapOfShapeStyle.hxx>
#if OCC_VERSION_HEX >= 0x070500
#  include <XCAFDoc_VisMaterialTool.hxx>
#endif

#include <algorithm>
#include <chrono>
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

// Connectivity is deliberately more conservative than OCCT's edge identity:
// two placed edges sharing a TShape must stay in one operation, because polygon
// commits change that shared TShape. The actual selected shapes keep their first
// encountered location/orientation; this identity map never rewrites geometry.
class MeshConnectivity {
public:
    std::size_t add()
    {
        const std::size_t index = m_parents.size();
        m_parents.push_back(index);
        m_sizes.push_back(1);
        return index;
    }

    std::size_t find(std::size_t index)
    {
        while (m_parents[index] != index) {
            m_parents[index] = m_parents[m_parents[index]];
            index = m_parents[index];
        }
        return index;
    }

    void unite(std::size_t first, std::size_t second)
    {
        first = this->find(first);
        second = this->find(second);
        if (first == second)
            return;
        if (m_sizes[first] < m_sizes[second])
            std::swap(first, second);
        m_parents[second] = first;
        m_sizes[first] += m_sizes[second];
    }

private:
    std::vector<std::size_t> m_parents;
    std::vector<std::size_t> m_sizes;
};

struct FinalMeshBatch {
    std::vector<std::size_t> items;
    std::size_t faces = 0;
    std::size_t edges = 0;
};

struct FinalMeshPlan {
    // Geometric faces plus independent geometric edges only. Mesh-only faces,
    // vertices and the source assembly/container topology remain untouched.
    std::vector<TopoDS_Shape> items;
    std::vector<FinalMeshBatch> batches;
    ProgressiveMesh::FinalMeshEvent statistics;
};

bool makeFinalMeshPlan(
        const TopoDS_Shape& shape,
        const ProgressiveMesh::FinalMeshSettings& settings,
        const std::function<bool()>& canceled,
        FinalMeshPlan& plan)
{
    MeshConnectivity connectivity;
    std::unordered_map<const TopoDS_TShape*, std::size_t> edgeOwner;
    std::unordered_map<const TopoDS_TShape*, std::size_t> vertexOwner;
    // OCCT's visitor retains the location of edges in faces, but clears the
    // location of independent edges. Use that same identity for edge counts;
    // the TShape-only map above is used exclusively to join components.
    TopTools_IndexedMapOfShape modelEdges;
    std::vector<std::size_t> modelEdgeOwners;
    auto addEdge = [&](const TopoDS_Edge& edge, std::size_t item) {
        const auto owner = edgeOwner.emplace(edge.TShape().get(), item);
        if (!owner.second)
            connectivity.unite(item, owner.first->second);
        const int edgeIndex = modelEdges.Add(edge);
        if (std::size_t(edgeIndex) > modelEdgeOwners.size())
            modelEdgeOwners.push_back(item);
    };
    auto addItem = [&](const TopoDS_Shape& item) {
        const std::size_t index = connectivity.add();
        plan.items.push_back(item);
        return index;
    };
    auto joinVertices = [&](const TopoDS_Shape& itemShape, std::size_t item) {
        for (TopExp_Explorer it(itemShape, TopAbs_VERTEX); it.More(); it.Next()) {
            if (canceled())
                return false;
            const auto owner = vertexOwner.emplace(it.Current().TShape().get(), item);
            if (!owner.second)
                connectivity.unite(item, owner.first->second);
        }
        return true;
    };

    // Match IMeshTools_ShapeExplorer: visit free edges before face edges.
    TopTools_MapOfShape freeEdges;
    for (TopExp_Explorer it(shape, TopAbs_EDGE, TopAbs_FACE); it.More(); it.Next()) {
        if (canceled())
            return false;
        const TopoDS_Edge& edge = TopoDS::Edge(it.Current());
        if (!BRepUtils::isGeometric(edge))
            continue;
        const TopoDS_Edge identity = TopoDS::Edge(edge.Located(TopLoc_Location()));
        if (freeEdges.Add(identity)) {
            const std::size_t item = addItem(edge);
            addEdge(identity, item);
            if (!joinVertices(edge, item))
                return false;
        }
    }

    TopTools_MapOfShape faces;
    for (TopExp_Explorer it(shape, TopAbs_FACE); it.More(); it.Next()) {
        if (canceled())
            return false;
        const TopoDS_Face& face = TopoDS::Face(it.Current());
        if (!faces.Add(face.Located(TopLoc_Location())) || !BRepUtils::isGeometric(face))
            continue;
        const std::size_t item = addItem(face);
        ++plan.statistics.uniqueFaces;
        // Include internal vertices as well as boundary endpoints. This is
        // conservative, and also keeps connected free-wire chains together.
        if (!joinVertices(face, item))
            return false;
        for (TopExp_Explorer edgeIt(face, TopAbs_EDGE); edgeIt.More(); edgeIt.Next()) {
            if (canceled())
                return false;
            const TopoDS_Edge& edge = TopoDS::Edge(edgeIt.Current());
            if (BRepUtils::isGeometric(edge))
                addEdge(edge, item);
        }
    }
    if (canceled())
        return false;

    // Item order is stable. In particular, retain face order within each
    // component so OCCT's surface-type ordering and first-pcurve choices match
    // the whole-root operation. No styles, labels or occurrence lists are built.
    std::vector<FinalMeshBatch> components;
    std::unordered_map<std::size_t, std::size_t> componentIndex;
    for (std::size_t index = 0; index < plan.items.size(); ++index) {
        if (canceled())
            return false;
        const std::size_t root = connectivity.find(index);
        auto entry = componentIndex.emplace(root, components.size());
        if (entry.second)
            components.emplace_back();
        FinalMeshBatch& component = components[entry.first->second];
        component.items.push_back(index);
        if (plan.items[index].ShapeType() == TopAbs_FACE)
            ++component.faces;
    }
    for (const std::size_t item : modelEdgeOwners) {
        if (canceled())
            return false;
        ++components[componentIndex.at(connectivity.find(item))].edges;
    }

    const std::size_t faceBudget = std::max(std::size_t(1), settings.faceBudget);
    const std::size_t edgeBudget = std::max(std::size_t(1), settings.edgeBudget);
    auto exceeds = [](std::size_t current, std::size_t extra, std::size_t budget) {
        return extra > budget || current > budget - extra;
    };
    FinalMeshBatch batch;
    for (const FinalMeshBatch& component : components) {
        if (canceled())
            return false;
        plan.statistics.maxComponentFaces = std::max(plan.statistics.maxComponentFaces, component.faces);
        plan.statistics.maxComponentEdges = std::max(plan.statistics.maxComponentEdges, component.edges);
        if (!batch.items.empty()
                && (exceeds(batch.faces, component.faces, faceBudget)
                    || exceeds(batch.edges, component.edges, edgeBudget)))
        {
            plan.batches.push_back(std::move(batch));
            batch = {};
        }
        batch.items.insert(batch.items.end(), component.items.begin(), component.items.end());
        batch.faces += component.faces;
        batch.edges += component.edges;
    }
    if (!batch.items.empty())
        plan.batches.push_back(std::move(batch));

    plan.statistics.topologyCountsAvailable = true;
    plan.statistics.uniqueEdges = modelEdgeOwners.size();
    plan.statistics.components = components.size();
    plan.statistics.batchCount = plan.batches.size();
    return !canceled();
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
        const IsCanceled& isCanceled,
        const FinalMeshSettings* execution)
{
    const std::function<bool()> canceled = [&] {
        return TaskProgress::isAbortRequested(progress) || (isCanceled && isCanceled());
    };
    if (canceled())
        return Result::Aborted;
    if (labelEntity.IsNull() || !XCaf::isShape(labelEntity))
        return Result::Completed;

    using Clock = std::chrono::steady_clock;
    const auto elapsedMs = [](const Clock::time_point& start) {
        return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    };
    const FinalMeshSettings defaultSettings;
    const FinalMeshSettings& settings = execution ? *execution : defaultSettings;
    auto notify = [&](const FinalMeshEvent& event) noexcept {
        try {
            if (settings.observer)
                settings.observer(event);
        }
        catch (...) {
            // Logging must not change meshing results or mask its exceptions.
        }
    };

    const auto planStart = Clock::now();
    const TopoDS_Shape rootShape = XCaf::shape(labelEntity);
    const OccBRepMeshParameters parameters = BRepMeshingUtils::parameters(rootShape, options);
    const TopoDS_Shape meshShape = finiteMeshShape(rootShape, canceled);
    if (canceled())
        return Result::Aborted;

    FinalMeshPlan plan;
    if (parameters.Relative) {
        // Relative deflection depends on OCCT's complete model bounding box.
        // Reusing the numeric parameters on a smaller group is not equivalent.
        plan.statistics.strategy = FinalMeshStrategy::WholeRootRelative;
        plan.statistics.batchCount = 1;
    }
    else if (!makeFinalMeshPlan(meshShape, settings, canceled, plan)) {
        return Result::Aborted;
    }
    plan.statistics.elapsedMs = elapsedMs(planStart);
    notify(plan.statistics);
    if (canceled())
        return Result::Aborted;

    const double totalWork = double(plan.statistics.uniqueFaces) + double(plan.statistics.uniqueEdges);
    for (std::size_t index = 0; index < plan.statistics.batchCount; ++index) {
        if (canceled())
            return Result::Aborted;
        FinalMeshEvent event = plan.statistics;
        event.phase = FinalMeshPhase::BatchStarted;
        event.batchIndex = index + 1;
        event.elapsedMs = 0;
        double portion = 100.;
        if (!parameters.Relative) {
            const FinalMeshBatch& batch = plan.batches[index];
            event.batchFaces = batch.faces;
            event.batchEdges = batch.edges;
            portion = 100. * (double(batch.faces) + double(batch.edges)) / totalWork;
        }
        TaskProgress batchProgress(progress, portion);
        notify(event);

        const auto batchStart = Clock::now();
        try {
            if (parameters.Relative) {
                BRepMeshingUtils::compute(meshShape, parameters, &batchProgress, canceled);
            }
            else {
                const FinalMeshBatch& batch = plan.batches[index];
                if (batch.items.size() == 1) {
                    BRepMeshingUtils::compute(plan.items[batch.items.front()], parameters, &batchProgress, canceled);
                }
                else {
                    TopoDS_Compound compound;
                    BRep_Builder builder;
                    builder.MakeCompound(compound);
                    for (const std::size_t item : batch.items) {
                        if (canceled())
                            break;
                        builder.Add(compound, plan.items[item]);
                    }
                    if (!canceled())
                        BRepMeshingUtils::compute(compound, parameters, &batchProgress, canceled);
                }
            }
        }
        catch (...) {
            event.phase = FinalMeshPhase::BatchFinished;
            event.elapsedMs = elapsedMs(batchStart);
            event.failed = true;
            notify(event);
            throw;
        }
        event.phase = FinalMeshPhase::BatchFinished;
        event.elapsedMs = elapsedMs(batchStart);
        event.aborted = canceled();
        notify(event);
        if (event.aborted)
            return Result::Aborted;
    }
    return canceled() ? Result::Aborted : Result::Completed;
}

} // namespace Mayo
