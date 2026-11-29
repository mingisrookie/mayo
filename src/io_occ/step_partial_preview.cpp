/****************************************************************************
** Copyright (c) 2026, Mayo contributors
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#include "step_partial_preview.h"
#include "../base/occ_handle.h"
#include "../base/occ_progress_indicator.h"
#include "../base/task_progress.h"
#include "../base/tkernel_utils.h"

#include <STEPCAFControl_Reader.hxx>

// The model-local STEP options used here were introduced with OCCT 7.8.
// Earlier OCCT versions retain the ordinary full-document transfer.
#if OCC_VERSION_HEX >= OCC_VERSION_CHECK(7, 8, 0)

#include <BRepBuilderAPI_Copy.hxx>
#include <Interface_EntityIterator.hxx>
#include <Interface_Graph.hxx>
#include <Message_ProgressScope.hxx>
#include <STEPConstruct_Assembly.hxx>
#include <STEPConstruct_ExternRefs.hxx>
#include <STEPControl_ActorRead.hxx>
#include <Standard_Failure.hxx>
#include <StepBasic_ProductDefinition.hxx>
#include <StepData_Factors.hxx>
#include <StepData_StepModel.hxx>
#include <StepGeom_Axis2Placement3d.hxx>
#include <StepGeom_CartesianTransformationOperator3d.hxx>
#include <StepRepr_ItemDefinedTransformation.hxx>
#include <StepRepr_MappedItem.hxx>
#include <StepRepr_NextAssemblyUsageOccurrence.hxx>
#include <StepRepr_ProductDefinitionShape.hxx>
#include <StepRepr_ShapeAspect.hxx>
#include <StepRepr_ShapeRepresentationRelationshipWithTransformation.hxx>
#include <StepShape_ContextDependentShapeRepresentation.hxx>
#include <StepShape_NonManifoldSurfaceShapeRepresentation.hxx>
#include <StepShape_ShapeDefinitionRepresentation.hxx>
#include <StepShape_ShapeRepresentation.hxx>
#include <TransferBRep.hxx>
#include <Transfer_TransientProcess.hxx>
#include <UnitsMethods.hxx>
#include <XCAFDoc_DocumentTool.hxx>
#include <XSControl_TransferReader.hxx>
#include <XSControl_WorkSession.hxx>
#if OCC_VERSION_HEX >= OCC_VERSION_CHECK(7, 9, 0)
#include <XSAlgo_ShapeProcessor.hxx>
#else
#include <XSAlgo.hxx>
#include <XSAlgo_AlgoContainer.hxx>
#endif

#include <cmath>
#include <unordered_map>
#include <unordered_set>

namespace Mayo::IO::Private {

namespace {

// Bound graph expansion before starting any conversion. Besides avoiding an
// unbounded occurrence list, this catches malformed/cyclic assembly graphs.
constexpr std::size_t MaxProducts = 100000;
constexpr std::size_t MaxOccurrences = 1000000;
constexpr unsigned MaxDepth = 256;

struct AssemblyEdge {
    int childId = 0;
    TopLoc_Location location;
};

struct Product {
    Handle(StepBasic_ProductDefinition) definition;
    Handle(StepShape_ShapeRepresentation) representation;
    std::vector<AssemblyEdge> children;
    std::vector<TopLoc_Location> instances;
    bool visited = false;
};

// Only inspects the STEP graph and computes placements. It does not transfer
// shapes, create XDE labels, or touch the reader's transient-process bindings.
class AssemblyPlan {
public:
    AssemblyPlan(STEPControl_Reader& reader, double lengthUnit, TaskProgress* progress)
        : m_reader(reader),
          m_model(Handle(StepData_StepModel)::DownCast(reader.Model())),
          m_graph(reader.WS()->Graph()),
          m_actor(new STEPControl_ActorRead(m_model)),
          m_scratchProcess(new Transfer_TransientProcess),
          m_progress(progress)
    {
        m_scratchProcess->SetModel(m_model);
        m_factors.SetCascadeUnit(lengthUnit);
    }

    bool build()
    {
        if (TaskProgress::isAbortRequested(m_progress) || m_model.IsNull()
                || !m_model->InternalParameters.ReadProductMode
                || m_model->InternalParameters.ReadIdeas
                || (int(m_model->InternalParameters.ReadAssemblyLevel) != 1
                    && int(m_model->InternalParameters.ReadAssemblyLevel) != 2))
        {
            return false;
        }

        STEPConstruct_ExternRefs externalRefs(m_reader.WS());
        externalRefs.LoadExternRefs();
        if (externalRefs.NbExternRefs() != 0)
            return false;

        std::vector<int> roots;
        const int rootCount = m_reader.NbRootsForTransfer();
        for (int i = 1; i <= rootCount; ++i) {
            const auto root = Handle(StepBasic_ProductDefinition)::DownCast(m_reader.RootForTransfer(i));
            if (root.IsNull() || !this->visitProduct(root, 0))
                return false;

            const int id = m_model->Number(root);
            // A single top-level part needs root-transformation semantics. Do
            // not cache it using the child-product semantics used below.
            if (m_products.at(id).children.empty())
                return false;

            roots.push_back(id);
        }

        if (roots.empty() || m_leaves.size() < 2)
            return false;

        // SRRs may connect a product's primary shape representation to its
        // actual BRep representation. Permit those inside one leaf product,
        // but not a connection that could convert another product early.
        for (const auto& entry : m_products) {
            if (TaskProgress::isAbortRequested(m_progress))
                return false;

            const Product& product = entry.second;
            bool hasGeometry = false;
            std::unordered_set<int> visited;
            if (!this->visitRepresentations(
                        product.representation, entry.first, product.children.empty(),
                        visited, hasGeometry, 0))
            {
                return false;
            }

            if (product.children.empty() && !hasGeometry)
                return false;
        }

        for (int rootId : roots) {
            if (!this->addOccurrences(rootId, TopLoc_Location(), 0))
                return false;
        }

        return true;
    }

    const std::vector<int>& leaves() const { return m_leaves; }
    const Product& product(int id) const { return m_products.at(id); }

private:
    bool visitProduct(const Handle(StepBasic_ProductDefinition)& definition, unsigned depth)
    {
        if (TaskProgress::isAbortRequested(m_progress) || definition.IsNull() || depth > MaxDepth)
            return false;

        const int id = m_model->Number(definition);
        if (id <= 0)
            return false;

        auto insertion = m_products.emplace(id, Product{});
        Product& product = insertion.first->second;
        if (!insertion.second)
            return product.visited; // A product still being visited is a cycle.

        if (m_products.size() > MaxProducts)
            return false;

        product.definition = definition;
        std::vector<Handle(StepRepr_NextAssemblyUsageOccurrence)> occurrences;
        for (auto refs = m_graph.Sharings(definition); refs.More(); refs.Next()) {
            if (TaskProgress::isAbortRequested(m_progress))
                return false;

            const auto pds = Handle(StepRepr_ProductDefinitionShape)::DownCast(refs.Value());
            if (!pds.IsNull()) {
                if (pds->Definition().ProductDefinition() != definition)
                    return false;

                for (auto shapeRefs = m_graph.Sharings(pds); shapeRefs.More(); shapeRefs.Next()) {
                    const auto sdr = Handle(StepShape_ShapeDefinitionRepresentation)::DownCast(shapeRefs.Value());
                    if (!sdr.IsNull()) {
                        if (!product.representation.IsNull()
                                || sdr->Definition().PropertyDefinition() != pds)
                        {
                            return false;
                        }

                        product.representation = Handle(StepShape_ShapeRepresentation)::DownCast(sdr->UsedRepresentation());
                        if (product.representation.IsNull())
                            return false;
                    }
                    else if (shapeRefs.Value()->IsKind(STANDARD_TYPE(StepRepr_ShapeAspect))) {
                        // Legacy hybrid shapes and PMI can introduce additional
                        // product representations. Leave ambiguous ownership to
                        // the unmodified STEPCAF importer.
                        return false;
                    }
                    else if (shapeRefs.Value()->IsKind(STANDARD_TYPE(StepRepr_NextAssemblyUsageOccurrence))) {
                        return false;
                    }
                }
            }

            const auto occurrence = Handle(StepRepr_NextAssemblyUsageOccurrence)::DownCast(refs.Value());
            if (!occurrence.IsNull() && occurrence->RelatingProductDefinition() == definition)
                occurrences.push_back(occurrence);
        }

        if (product.representation.IsNull() || product.representation->ContextOfItems().IsNull())
            return false;

        const int representationId = m_model->Number(product.representation);
        if (representationId <= 0 || !m_representationOwners.emplace(representationId, id).second)
            return false;

        for (const auto& occurrence : occurrences) {
            const auto child = occurrence->RelatedProductDefinition();
            if (!this->visitProduct(child, depth + 1))
                return false;

            AssemblyEdge edge;
            edge.childId = m_model->Number(child);
            if (!this->readOccurrence(occurrence, product, m_products.at(edge.childId), &edge.location))
                return false;

            product.children.push_back(std::move(edge));
        }

        if (product.children.empty())
            m_leaves.push_back(id);

        product.visited = true;
        return true;
    }

    bool readOccurrence(
            const Handle(StepRepr_NextAssemblyUsageOccurrence)& occurrence,
            const Product& parent,
            const Product& child,
            TopLoc_Location* location)
    {
        Handle(StepShape_ContextDependentShapeRepresentation) cdsr;
        for (auto refs = m_graph.Sharings(occurrence); refs.More(); refs.Next()) {
            const auto pds = Handle(StepRepr_ProductDefinitionShape)::DownCast(refs.Value());
            if (pds.IsNull())
                continue;

            for (auto shapeRefs = m_graph.Sharings(pds); shapeRefs.More(); shapeRefs.Next()) {
                const auto next = Handle(StepShape_ContextDependentShapeRepresentation)::DownCast(shapeRefs.Value());
                if (next.IsNull())
                    continue;

                if (!cdsr.IsNull() || next->RepresentedProductRelation() != pds
                        || pds->Definition().ProductDefinitionRelationship() != occurrence)
                {
                    return false;
                }

                cdsr = next;
            }
        }

        if (cdsr.IsNull() || cdsr->RepresentationRelation().IsNull())
            return false;

        const auto relation = cdsr->RepresentationRelation();
        const bool forward = relation->Rep1() == child.representation
                && relation->Rep2() == parent.representation;
        const bool reversed = relation->Rep2() == child.representation
                && relation->Rep1() == parent.representation;
        if (!forward && !reversed)
            return false;

        const auto withTransform = Handle(StepRepr_ShapeRepresentationRelationshipWithTransformation)::DownCast(relation);
        if (!withTransform.IsNull()) {
            const auto transform = withTransform->TransformationOperator();
            const auto itemTransform = transform.ItemDefinedTransformation();
            if (itemTransform.IsNull()) {
                if (Handle(StepGeom_CartesianTransformationOperator3d)::DownCast(transform.Value()).IsNull())
                    return false;
            }
            else if (Handle(StepGeom_Axis2Placement3d)::DownCast(itemTransform->TransformItem1()).IsNull()
                    || Handle(StepGeom_Axis2Placement3d)::DownCast(itemTransform->TransformItem2()).IsNull())
            {
                return false;
            }
        }

        // Use exactly the unit-aware SRR calculation and NAUO reversal rule
        // used by STEPControl_ActorRead's recursive assembly transfer.
        gp_Trsf transform;
        m_actor->ComputeSRRWT(relation, m_scratchProcess, transform, m_factors);
        if (STEPConstruct_Assembly::CheckSRRReversesNAUO(m_graph, cdsr))
            transform.Invert();

        if (std::abs(transform.ScaleFactor() - 1.) > 1.e-12)
            return false;

        for (int row = 1; row <= 3; ++row) {
            for (int col = 1; col <= 4; ++col) {
                if (!std::isfinite(transform.Value(row, col)))
                    return false;
            }
        }

        *location = TopLoc_Location(transform);
        m_assemblyRelationships.insert(m_model->Number(relation));
        return true;
    }

    bool visitRepresentations(
            const Handle(StepShape_ShapeRepresentation)& representation,
            int ownerId,
            bool isLeaf,
            std::unordered_set<int>& visited,
            bool& hasGeometry,
            unsigned depth)
    {
        if (TaskProgress::isAbortRequested(m_progress)
                || representation.IsNull() || depth > MaxDepth || representation->ContextOfItems().IsNull())
            return false;

        const int id = m_model->Number(representation);
        if (id <= 0)
            return false;
        if (!visited.insert(id).second)
            return true;

        const auto owner = m_representationOwners.emplace(id, ownerId);
        if (owner.first->second != ownerId)
            return false;

        if (representation->IsKind(STANDARD_TYPE(StepShape_NonManifoldSurfaceShapeRepresentation)))
            return false;

        for (int i = 1; i <= representation->NbItems(); ++i) {
            if (TaskProgress::isAbortRequested(m_progress))
                return false;

            const auto item = representation->ItemsValue(i);
            if (item.IsNull() || item->IsKind(STANDARD_TYPE(StepRepr_MappedItem)))
                return false;
            if (!isLeaf && !item->IsKind(STANDARD_TYPE(StepGeom_Axis2Placement3d)))
                return false;

            // Two differently named products may refer to the same BRep item.
            // Do not count their already-shared geometry as separate pending
            // conversions when reporting first-frame progress.
            if (isLeaf && m_actor->Recognize(item)) {
                const auto itemOwner = m_geometryItemOwners.emplace(m_model->Number(item), ownerId);
                if (itemOwner.first->second != ownerId)
                    return false;
            }
        }

        hasGeometry = hasGeometry || m_actor->Recognize(representation);
        for (auto refs = m_graph.Sharings(representation); refs.More(); refs.Next()) {
            const auto relation = Handle(StepRepr_ShapeRepresentationRelationship)::DownCast(refs.Value());
            if (relation.IsNull() || m_assemblyRelationships.count(m_model->Number(relation)))
                continue;

            if (!isLeaf || !m_model->InternalParameters.ReadRelationship)
                return false;

            const auto related = relation->Rep1() == representation ? relation->Rep2() : relation->Rep1();
            if (!this->visitRepresentations(
                        Handle(StepShape_ShapeRepresentation)::DownCast(related), ownerId,
                        true, visited, hasGeometry, depth + 1))
            {
                return false;
            }
        }

        return true;
    }

    bool addOccurrences(int id, const TopLoc_Location& location, unsigned depth)
    {
        if (TaskProgress::isAbortRequested(m_progress)
                || depth > MaxDepth || ++m_occurrenceCount > MaxOccurrences)
            return false;

        Product& product = m_products.at(id);
        if (product.children.empty()) {
            product.instances.push_back(location);
            return true;
        }

        for (const AssemblyEdge& child : product.children) {
            if (!this->addOccurrences(child.childId, location * child.location, depth + 1))
                return false;
        }

        return true;
    }

    STEPControl_Reader& m_reader;
    Handle(StepData_StepModel) m_model;
    const Interface_Graph& m_graph;
    Handle(STEPControl_ActorRead) m_actor;
    Handle(Transfer_TransientProcess) m_scratchProcess;
    StepData_Factors m_factors;
    std::unordered_map<int, Product> m_products;
    std::unordered_map<int, int> m_representationOwners;
    std::unordered_map<int, int> m_geometryItemOwners;
    std::unordered_set<int> m_assemblyRelationships;
    std::vector<int> m_leaves;
    std::size_t m_occurrenceCount = 0;
    TaskProgress* m_progress = nullptr;
};

class ScopedChildProductTransfer {
public:
    explicit ScopedChildProductTransfer(const Handle(StepData_StepModel)& model)
        : m_model(model), m_readRootTransformation(model->InternalParameters.ReadRootTransformation)
    {
        // Public TransferEntity normally applies root axes. Recursive NAUO
        // transfer deliberately does not: applying them here would poison the
        // reused binder and double-transform the final assembly component.
        m_model->InternalParameters.ReadRootTransformation = false;
    }

    ~ScopedChildProductTransfer()
    {
        m_model->InternalParameters.ReadRootTransformation = m_readRootTransformation;
    }

private:
    Handle(StepData_StepModel) m_model;
    bool m_readRootTransformation;
};

} // namespace

StepPartialPreviewResult stepPartialPreview(
        STEPCAFControl_Reader& reader,
        const Handle(TDocStd_Document)& document,
        TaskProgress* progress,
        const Reader::PartialShapeCallback& publish,
        const Reader::GeometryProgressCallback& geometryProgress)
{
    if (!publish || document.IsNull())
        return StepPartialPreviewResult::Unsupported;
    if (TaskProgress::isAbortRequested(progress))
        return StepPartialPreviewResult::Aborted;

    STEPControl_Reader& shapeReader = reader.ChangeReader();
    const auto model = Handle(StepData_StepModel)::DownCast(shapeReader.Model());
    if (model.IsNull())
        return StepPartialPreviewResult::Unsupported;

    const auto transferReader = shapeReader.WS()->TransferReader();
    const auto oldProcess = transferReader->TransientProcess();
    if (!oldProcess.IsNull() && oldProcess->NbMapped() != 0)
        return StepPartialPreviewResult::Unsupported;

    // Match STEPCAFControl_Reader::prepareUnits, including a caller-specified
    // document unit. Per-representation units are handled by OCCT itself.
    double lengthUnit = 1.;
    const bool documentHasUnit = XCAFDoc_DocumentTool::GetLengthUnit(
                document, lengthUnit, UnitsMethods_LengthUnit_Millimeter);
    if (!documentHasUnit) {
#if OCC_VERSION_HEX >= OCC_VERSION_CHECK(7, 9, 0)
        XSAlgo_ShapeProcessor::PrepareForTransfer();
#else
        XSAlgo::AlgoContainer()->PrepareForTransfer();
#endif
        lengthUnit = UnitsMethods::GetCasCadeLengthUnit();
    }

    AssemblyPlan plan(shapeReader, lengthUnit, progress);
    try {
        if (!plan.build()) {
            if (TaskProgress::isAbortRequested(progress))
                return StepPartialPreviewResult::Aborted;

            return StepPartialPreviewResult::Unsupported;
        }
    }
    catch (const Standard_Failure&) {
        // Preflight has only used its own scratch process. A malformed or
        // unusual graph can still be handled by the ordinary importer.
        return StepPartialPreviewResult::Unsupported;
    }

    if (TaskProgress::isAbortRequested(progress))
        return StepPartialPreviewResult::Aborted;

    const std::size_t total = plan.leaves().size();
    if (geometryProgress)
        geometryProgress(0, total);

    if (!documentHasUnit)
        XCAFDoc_DocumentTool::SetLengthUnit(document, lengthUnit, UnitsMethods_LengthUnit_Millimeter);

    model->SetLocalLengthUnit(lengthUnit);
    const ScopedChildProductTransfer childProductTransfer(model);
    TaskProgress conversionProgress(progress, 80.);
    const auto indicator = makeOccHandle<OccProgressIndicator>(&conversionProgress);
    Message_ProgressScope conversion(indicator->Start(), "STEP products", int(total));
    std::size_t completed = 0;
    for (int id : plan.leaves()) {
        if (TaskProgress::isAbortRequested(progress) || !conversion.More())
            return StepPartialPreviewResult::Aborted;

        const Product& product = plan.product(id);
        const bool ok = shapeReader.TransferEntity(product.definition, conversion.Next());
        if (TaskProgress::isAbortRequested(progress))
            return StepPartialPreviewResult::Aborted;
        if (!ok)
            continue; // Retain OCCT's normal diagnostics/partial-import policy.

        ++completed;
        if (geometryProgress)
            geometryProgress(completed, total);

        const TopoDS_Shape source = TransferBRep::ShapeResult(
                    transferReader->TransientProcess(), product.definition);
        if (source.IsNull())
            continue;

        // A synchronous callback may mesh the preview. Copy topology, geometry
        // and any existing triangulations so it cannot change the transfer
        // bindings. copyGeom=true makes OCCT deep-copy Poly_Triangulation too.
        BRepBuilderAPI_Copy copy(source, true, true);
        if (TaskProgress::isAbortRequested(progress))
            return StepPartialPreviewResult::Aborted;

        Reader::PartialShape packet;
        packet.shape = copy.Shape();
        packet.instances = product.instances;
        packet.productId = std::uint64_t(id);
        packet.completedProducts = completed;
        packet.totalProducts = total;
        if (!publish(std::move(packet)))
            return StepPartialPreviewResult::Aborted;
    }

    return StepPartialPreviewResult::Completed;
}

} // namespace Mayo::IO::Private

#else

namespace Mayo::IO::Private {

StepPartialPreviewResult stepPartialPreview(
        STEPCAFControl_Reader&,
        const Handle(TDocStd_Document)&,
        TaskProgress*,
        const Reader::PartialShapeCallback&,
        const Reader::GeometryProgressCallback&)
{
    return StepPartialPreviewResult::Unsupported;
}

} // namespace Mayo::IO::Private

#endif
