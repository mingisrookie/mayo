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
#include <StepBasic_DocumentFile.hxx>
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
#include <TColStd_HSequenceOfTransient.hxx>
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

#include <algorithm>
#include <cmath>
#include <chrono>
#include <exception>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace Mayo::IO::Private {

namespace {

// Bound graph expansion before starting any conversion. Besides avoiding an
// unbounded occurrence list, this catches malformed/cyclic assembly graphs.
constexpr std::size_t MaxProducts = 100000;
constexpr std::size_t MaxOccurrences = 1000000;
constexpr unsigned MaxDepth = 256;

using ProfileClock = std::chrono::steady_clock;

double profileElapsedMs(ProfileClock::time_point begin)
{
    return std::chrono::duration<double, std::milli>(ProfileClock::now() - begin).count();
}

class ProductProgressIndicator : public OccProgressIndicator {
public:
    explicit ProductProgressIndicator(TaskProgress* progress)
        : OccProgressIndicator(progress)
    {}

    void beginProduct(StepProductTiming* timing)
    {
        m_timing = nullptr;
        if (!timing)
            return;
        // Assign the potentially allocating name before publishing the pointer.
        m_scope = "product transfer";
        m_since = ProfileClock::now();
        m_timing = timing;
    }

    void finishProduct()
    {
        // Detach before accounting, which may allocate. Even bad_alloc during
        // unwinding must not leave a pointer to a destroyed product record.
        StepProductTiming* timing = std::exchange(m_timing, nullptr);
        this->accountInterval(timing);
    }

    void Show(const Message_ProgressScope& scope, bool force) override
    {
        if (m_timing && scope.Name() && m_scope != scope.Name()) {
            this->accountInterval(m_timing);
            m_scope = scope.Name();
        }

        OccProgressIndicator::Show(scope, force);
    }

private:
    void accountInterval(StepProductTiming* timing)
    {
        if (!timing)
            return;

        const auto now = ProfileClock::now();
        const double elapsed = std::chrono::duration<double, std::milli>(now - m_since).count();
        auto& operations = timing->operations;
        auto it = std::find_if(operations.begin(), operations.end(),
                              [&](const auto& operation) { return operation.progressScope == m_scope; });
        if (it != operations.end()) {
            it->elapsedMs += elapsed;
        }
        else if (operations.size() < MaxOperationNames) {
            operations.push_back({m_scope, elapsed});
        }
        else {
            if (operations.size() == MaxOperationNames)
                operations.push_back({"other progress scopes", 0});
            operations.back().elapsedMs += elapsed;
        }
        m_since = now;
    }

    StepProductTiming* m_timing = nullptr;
    static constexpr std::size_t MaxOperationNames = 64;
    std::string m_scope;
    ProfileClock::time_point m_since;
};

StepPartialPreviewDiagnostic makeDiagnostic(
        StepPartialPreviewDiagnostic::Kind kind,
        const char* code, std::string reason,
        const Handle(StepData_StepModel)& model = {},
        const Handle(Standard_Transient)& entity = {})
{
    StepPartialPreviewDiagnostic result;
    result.kind = kind;
    result.code = code;
    result.reason = std::move(reason);
    if (!model.IsNull() && !entity.IsNull()) {
        result.entityId = model->IdentLabel(entity);
        result.modelIndex = model->Number(entity);
    }
    return result;
}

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
    AssemblyPlan(STEPControl_Reader& reader, double lengthUnit, TaskProgress* progress,
                 const StepPartialPreviewDiagnosticCallback& diagnostic)
        : m_reader(reader),
          m_model(Handle(StepData_StepModel)::DownCast(reader.Model())),
          m_graph(reader.WS()->Graph()),
          m_actor(new STEPControl_ActorRead(m_model)),
          m_scratchProcess(new Transfer_TransientProcess),
          m_progress(progress),
          m_diagnostic(diagnostic)
    {
        m_scratchProcess->SetModel(m_model);
        m_factors.SetCascadeUnit(lengthUnit);
    }

    bool build()
    {
        if (TaskProgress::isAbortRequested(m_progress))
            return false;
        if (m_model.IsNull())
            return this->fail("missing-step-model", "The reader has no STEP model");
        if (!m_model->InternalParameters.ReadProductMode)
            return this->fail("product-mode-disabled", "STEP product-based transfer is disabled");
        if (m_model->InternalParameters.ReadIdeas)
            return this->fail("ideas-mode", "I-DEAS compatibility transfer requires the ordinary importer");
        if (int(m_model->InternalParameters.ReadAssemblyLevel) != 1
                && int(m_model->InternalParameters.ReadAssemblyLevel) != 2)
        {
            return this->fail("unsupported-assembly-level", "The configured STEP assembly transfer mode is unsupported");
        }

        STEPConstruct_ExternRefs externalRefs(m_reader.WS());
        externalRefs.LoadExternRefs();
        if (externalRefs.NbExternRefs() != 0) {
            Handle(Standard_Transient) entity = externalRefs.ProdDef(1);
            if (entity.IsNull())
                entity = externalRefs.DocFile(1);
            return this->fail("external-reference", "The STEP model references an external document", entity);
        }

        std::vector<int> roots;
        const int rootCount = m_reader.NbRootsForTransfer();
        for (int i = 1; i <= rootCount; ++i) {
            m_contextEntity = m_reader.RootForTransfer(i);
            const auto root = Handle(StepBasic_ProductDefinition)::DownCast(m_contextEntity);
            if (root.IsNull())
                return this->fail("non-product-root", "A transfer root is not a PRODUCT_DEFINITION", m_contextEntity);
            bool emptyIndependent = false;
            if (!this->checkEmptyIndependentRoot(root, &emptyIndependent))
                return false;
            if (emptyIndependent)
                continue;
            if (!this->visitProduct(root, 0))
                return false;

            const int id = m_model->Number(root);
            // A single top-level part needs root-transformation semantics. Do
            // not cache it using the child-product semantics used below.
            if (m_products.at(id).children.empty())
                return this->fail("top-level-geometric-part", "A geometric top-level part needs ordinary root-transformation semantics", root);

            roots.push_back(id);
        }

        if (roots.empty())
            return this->fail("no-assembly-roots", "No supported assembly root remains after inspecting the transfer roots");
        if (m_leaves.size() < 2)
            return this->fail("too-few-leaf-products", "The assembly contains fewer than two distinct geometric leaf products", m_products.at(roots.front()).definition);

        // SRRs may connect a product's primary shape representation to its
        // actual BRep representation. Permit those inside one leaf product,
        // but not a connection that could convert another product early.
        for (const auto& entry : m_products) {
            if (TaskProgress::isAbortRequested(m_progress))
                return false;

            const Product& product = entry.second;
            m_contextEntity = product.representation;
            bool hasGeometry = false;
            std::unordered_set<int> visited;
            if (!this->visitRepresentations(
                        product.representation, entry.first, product.children.empty(),
                        visited, hasGeometry, 0))
            {
                return false;
            }

            if (product.children.empty() && !hasGeometry)
                return this->fail("leaf-without-geometry", "A leaf product has no recognized transferable geometry", product.definition);
        }

        for (int rootId : roots) {
            if (!this->addOccurrences(rootId, TopLoc_Location(), 0))
                return false;
        }

        return true;
    }

    const std::vector<int>& leaves() const { return m_leaves; }
    const Product& product(int id) const { return m_products.at(id); }
    const StepPartialPreviewDiagnostic& failure() const { return m_failure; }
    const Handle(Standard_Transient)& contextEntity() const { return m_contextEntity; }

private:
    bool fail(const char* code, std::string reason, const Handle(Standard_Transient)& entity = {})
    {
        if (m_failure.code.empty())
            m_failure = makeDiagnostic(StepPartialPreviewDiagnostic::Kind::Fallback,
                                      code, std::move(reason), m_model, entity);
        return false;
    }

    // This exception is deliberately narrower than "has no direct SDR".
    // Independent metadata roots may have a PDS but no geometry at all. A
    // product related through any other entity, however, could acquire geometry
    // through a property, shape aspect, or alternate representation. Only a
    // closed PD -> PDS metadata island is proven safe to omit from this preview
    // plan. The original model and the final ordinary STEPCAF transfer are not
    // changed, so all roots remain available to the complete importer.
    bool checkEmptyIndependentRoot(
            const Handle(StepBasic_ProductDefinition)& definition, bool* isEmpty)
    {
        *isEmpty = false;
        if (m_model->Number(definition) <= 0)
            return this->fail("product-outside-model", "A transfer-root product is not an entity in this STEP model", definition);
        std::vector<Handle(StepRepr_ProductDefinitionShape)> shapes;
        bool hasAssemblyRelation = false;
        bool hasDirectRepresentation = false;
        for (auto refs = m_graph.Sharings(definition); refs.More(); refs.Next()) {
            if (TaskProgress::isAbortRequested(m_progress))
                return false;
            m_contextEntity = refs.Value();
            if (refs.Value()->IsKind(STANDARD_TYPE(StepRepr_NextAssemblyUsageOccurrence))) {
                hasAssemblyRelation = true; // Neither parents nor children may be skipped.
                continue;
            }
            const auto pds = Handle(StepRepr_ProductDefinitionShape)::DownCast(refs.Value());
            if (pds.IsNull() || pds->Definition().ProductDefinition() != definition)
                continue;
            shapes.push_back(pds);
            for (auto shapeRefs = m_graph.Sharings(pds); shapeRefs.More(); shapeRefs.Next()) {
                if (TaskProgress::isAbortRequested(m_progress))
                    return false;
                if (shapeRefs.Value()->IsKind(STANDARD_TYPE(StepShape_ShapeDefinitionRepresentation)))
                    hasDirectRepresentation = true;
            }
        }

        // Geometric or assembly roots continue through exactly the established
        // conservative graph validation. A missing PDS is not evidence of an
        // intentionally empty product and must also use that normal validation.
        if (hasAssemblyRelation || hasDirectRepresentation || shapes.empty())
            return true;

        for (auto refs = m_graph.Sharings(definition); refs.More(); refs.Next()) {
            if (TaskProgress::isAbortRequested(m_progress))
                return false;
            m_contextEntity = refs.Value();
            const auto pds = Handle(StepRepr_ProductDefinitionShape)::DownCast(refs.Value());
            if (pds.IsNull() || pds->Definition().ProductDefinition() != definition) {
                return this->fail("ambiguous-empty-root-link",
                    "A product without a direct shape representation has another association; indirect geometry cannot be excluded",
                    refs.Value());
            }
        }
        for (const auto& pds : shapes) {
            for (auto refs = m_graph.Sharings(pds); refs.More(); refs.Next()) {
                if (TaskProgress::isAbortRequested(m_progress))
                    return false;
                m_contextEntity = refs.Value();
                return this->fail("ambiguous-empty-root-shape-link",
                    "A representation-free product shape has associated data; indirect or alternate geometry cannot be excluded",
                    refs.Value());
            }
        }

        *isEmpty = true;
        if (m_diagnostic) {
            m_diagnostic(makeDiagnostic(StepPartialPreviewDiagnostic::Kind::SkippedEmptyRoot,
                "empty-independent-root",
                "Independent top-level product has PRODUCT_DEFINITION_SHAPE but no representation, assembly relation, or other geometry association; omitted only from the preview plan",
                m_model, definition));
        }
        return true;
    }

    bool visitProduct(const Handle(StepBasic_ProductDefinition)& definition, unsigned depth)
    {
        if (TaskProgress::isAbortRequested(m_progress))
            return false;
        m_contextEntity = definition;
        if (definition.IsNull())
            return this->fail("null-product", "An assembly relation has no child PRODUCT_DEFINITION");
        if (depth > MaxDepth)
            return this->fail("product-depth-limit", "The product hierarchy exceeds the supported traversal depth", definition);

        const int id = m_model->Number(definition);
        if (id <= 0)
            return this->fail("product-outside-model", "A product definition is not an entity in this STEP model", definition);

        auto insertion = m_products.emplace(id, Product{});
        Product& product = insertion.first->second;
        if (!insertion.second)
            return product.visited || this->fail("cyclic-product-hierarchy", "The product hierarchy contains a cycle", definition);

        if (m_products.size() > MaxProducts)
            return this->fail("product-count-limit", "The product hierarchy exceeds the supported product count", definition);

        product.definition = definition;
        std::vector<Handle(StepRepr_NextAssemblyUsageOccurrence)> occurrences;
        for (auto refs = m_graph.Sharings(definition); refs.More(); refs.Next()) {
            if (TaskProgress::isAbortRequested(m_progress))
                return false;

            const auto pds = Handle(StepRepr_ProductDefinitionShape)::DownCast(refs.Value());
            if (!pds.IsNull()) {
                m_contextEntity = pds;
                if (pds->Definition().ProductDefinition() != definition)
                    return this->fail("product-shape-owner-mismatch", "PRODUCT_DEFINITION_SHAPE does not identify its expected product", pds);

                for (auto shapeRefs = m_graph.Sharings(pds); shapeRefs.More(); shapeRefs.Next()) {
                    const auto sdr = Handle(StepShape_ShapeDefinitionRepresentation)::DownCast(shapeRefs.Value());
                    if (!sdr.IsNull()) {
                        m_contextEntity = sdr;
                        if (!product.representation.IsNull()
                                || sdr->Definition().PropertyDefinition() != pds)
                        {
                            return this->fail("ambiguous-product-representation", "A product has multiple shape representations or an inconsistent representation owner", sdr);
                        }

                        product.representation = Handle(StepShape_ShapeRepresentation)::DownCast(sdr->UsedRepresentation());
                        if (product.representation.IsNull())
                            return this->fail("non-shape-product-representation", "A product's shape definition uses an unsupported representation type", sdr);
                    }
                    else if (shapeRefs.Value()->IsKind(STANDARD_TYPE(StepRepr_ShapeAspect))) {
                        // Legacy hybrid shapes and PMI can introduce additional
                        // product representations. Leave ambiguous ownership to
                        // the unmodified STEPCAF importer.
                        return this->fail("product-shape-aspect", "A product shape aspect can introduce additional product representations", shapeRefs.Value());
                    }
                    else if (shapeRefs.Value()->IsKind(STANDARD_TYPE(StepRepr_NextAssemblyUsageOccurrence))) {
                        return this->fail("indirect-assembly-relation", "An assembly occurrence is associated through PRODUCT_DEFINITION_SHAPE", shapeRefs.Value());
                    }
                }
            }

            const auto occurrence = Handle(StepRepr_NextAssemblyUsageOccurrence)::DownCast(refs.Value());
            if (!occurrence.IsNull() && occurrence->RelatingProductDefinition() == definition)
                occurrences.push_back(occurrence);
        }

        if (product.representation.IsNull())
            return this->fail("missing-product-representation", "A required product has no supported SHAPE_DEFINITION_REPRESENTATION", definition);
        if (product.representation->ContextOfItems().IsNull())
            return this->fail("missing-representation-context", "A product representation has no geometric context", product.representation);

        const int representationId = m_model->Number(product.representation);
        if (representationId <= 0)
            return this->fail("representation-outside-model", "A product representation is not in this STEP model", product.representation);
        if (!m_representationOwners.emplace(representationId, id).second)
            return this->fail("shared-product-representation", "Different products share the same primary representation", product.representation);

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
        m_contextEntity = occurrence;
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
                    return this->fail("ambiguous-occurrence-placement", "An assembly occurrence has multiple or inconsistent context-dependent shape representations", next);
                }

                cdsr = next;
            }
        }

        if (cdsr.IsNull() || cdsr->RepresentationRelation().IsNull())
            return this->fail("missing-occurrence-placement", "An assembly occurrence has no supported representation relationship", occurrence);

        const auto relation = cdsr->RepresentationRelation();
        m_contextEntity = relation;
        const bool forward = relation->Rep1() == child.representation
                && relation->Rep2() == parent.representation;
        const bool reversed = relation->Rep2() == child.representation
                && relation->Rep1() == parent.representation;
        if (!forward && !reversed)
            return this->fail("occurrence-representation-mismatch", "An occurrence relationship does not join the expected parent and child representations", relation);

        const auto withTransform = Handle(StepRepr_ShapeRepresentationRelationshipWithTransformation)::DownCast(relation);
        if (!withTransform.IsNull()) {
            const auto transform = withTransform->TransformationOperator();
            const auto itemTransform = transform.ItemDefinedTransformation();
            if (itemTransform.IsNull()) {
                if (Handle(StepGeom_CartesianTransformationOperator3d)::DownCast(transform.Value()).IsNull())
                    return this->fail("unsupported-occurrence-transform", "An occurrence uses an unsupported transformation operator", relation);
            }
            else if (Handle(StepGeom_Axis2Placement3d)::DownCast(itemTransform->TransformItem1()).IsNull()
                    || Handle(StepGeom_Axis2Placement3d)::DownCast(itemTransform->TransformItem2()).IsNull())
            {
                return this->fail("unsupported-occurrence-axes", "An occurrence transformation does not use two 3D axis placements", itemTransform);
            }
        }

        // Use exactly the unit-aware SRR calculation and NAUO reversal rule
        // used by STEPControl_ActorRead's recursive assembly transfer.
        gp_Trsf transform;
        m_actor->ComputeSRRWT(relation, m_scratchProcess, transform, m_factors);
        if (STEPConstruct_Assembly::CheckSRRReversesNAUO(m_graph, cdsr))
            transform.Invert();

        if (std::abs(transform.ScaleFactor() - 1.) > 1.e-12)
            return this->fail("scaled-occurrence-transform", "An assembly occurrence has a non-unit scale factor", relation);

        for (int row = 1; row <= 3; ++row) {
            for (int col = 1; col <= 4; ++col) {
                if (!std::isfinite(transform.Value(row, col)))
                    return this->fail("non-finite-occurrence-transform", "An assembly occurrence has a non-finite transformation", relation);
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
        if (TaskProgress::isAbortRequested(m_progress))
            return false;
        m_contextEntity = representation;
        if (representation.IsNull())
            return this->fail("unsupported-related-representation", "A related representation is not a supported shape representation", m_products.at(ownerId).definition);
        if (depth > MaxDepth)
            return this->fail("representation-depth-limit", "The representation relationship graph exceeds the supported depth", representation);
        if (representation->ContextOfItems().IsNull())
            return this->fail("missing-representation-context", "A shape representation has no geometric context", representation);

        const int id = m_model->Number(representation);
        if (id <= 0)
            return this->fail("representation-outside-model", "A shape representation is not an entity in this STEP model", representation);
        if (!visited.insert(id).second)
            return true;

        const auto owner = m_representationOwners.emplace(id, ownerId);
        if (owner.first->second != ownerId)
            return this->fail("cross-product-representation", "A representation relationship reaches geometry owned by a different product", representation);

        if (representation->IsKind(STANDARD_TYPE(StepShape_NonManifoldSurfaceShapeRepresentation)))
            return this->fail("non-manifold-representation", "Non-manifold surface representations require the ordinary importer", representation);

        for (int i = 1; i <= representation->NbItems(); ++i) {
            if (TaskProgress::isAbortRequested(m_progress))
                return false;

            const auto item = representation->ItemsValue(i);
            m_contextEntity = item;
            if (item.IsNull())
                return this->fail("null-representation-item", "A shape representation contains a null item", representation);
            if (item->IsKind(STANDARD_TYPE(StepRepr_MappedItem)))
                return this->fail("mapped-representation-item", "Mapped representation items require the ordinary importer", item);
            if (!isLeaf && !item->IsKind(STANDARD_TYPE(StepGeom_Axis2Placement3d)))
                return this->fail("assembly-own-geometry", "An assembly representation contains its own non-placement geometry", item);

            // Two differently named products may refer to the same BRep item.
            // Do not count their already-shared geometry as separate pending
            // conversions when reporting first-frame progress.
            if (isLeaf && m_actor->Recognize(item)) {
                const auto itemOwner = m_geometryItemOwners.emplace(m_model->Number(item), ownerId);
                if (itemOwner.first->second != ownerId)
                    return this->fail("shared-product-geometry", "Different products share the same recognized geometric item", item);
            }
        }

        m_contextEntity = representation;
        hasGeometry = hasGeometry || m_actor->Recognize(representation);
        for (auto refs = m_graph.Sharings(representation); refs.More(); refs.Next()) {
            const auto relation = Handle(StepRepr_ShapeRepresentationRelationship)::DownCast(refs.Value());
            if (relation.IsNull() || m_assemblyRelationships.count(m_model->Number(relation)))
                continue;

            m_contextEntity = relation;
            if (!isLeaf)
                return this->fail("additional-assembly-representation", "An assembly has a representation relationship outside its occurrence graph", relation);
            if (!m_model->InternalParameters.ReadRelationship)
                return this->fail("representation-relationships-disabled", "A leaf needs a representation relationship but relationship reading is disabled", relation);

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
        if (TaskProgress::isAbortRequested(m_progress))
            return false;

        Product& product = m_products.at(id);
        m_contextEntity = product.definition;
        if (depth > MaxDepth)
            return this->fail("occurrence-depth-limit", "The expanded occurrence hierarchy exceeds the supported depth", product.definition);
        if (++m_occurrenceCount > MaxOccurrences)
            return this->fail("occurrence-count-limit", "The assembly exceeds the supported expanded occurrence count", product.definition);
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
    const StepPartialPreviewDiagnosticCallback& m_diagnostic;
    StepPartialPreviewDiagnostic m_failure;
    Handle(Standard_Transient) m_contextEntity;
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
        const Reader::GeometryProgressCallback& geometryProgress,
        const StepPartialPreviewDiagnosticCallback& diagnostic,
        const StepProductTimingCallback& productTiming)
{
    const auto unsupported = [&](const char* code, std::string reason,
                                 const Handle(StepData_StepModel)& model = Handle(StepData_StepModel)(),
                                 const Handle(Standard_Transient)& entity = Handle(Standard_Transient)()) {
        if (diagnostic) {
            diagnostic(makeDiagnostic(StepPartialPreviewDiagnostic::Kind::Fallback,
                                      code, std::move(reason), model, entity));
        }
        return StepPartialPreviewResult::Unsupported;
    };
    if (!publish)
        return unsupported("missing-preview-callback", "No partial-shape preview callback was supplied");
    if (document.IsNull())
        return unsupported("missing-target-document", "No target document was supplied for STEP transfer");
    if (TaskProgress::isAbortRequested(progress))
        return StepPartialPreviewResult::Aborted;

    STEPControl_Reader& shapeReader = reader.ChangeReader();
    const auto model = Handle(StepData_StepModel)::DownCast(shapeReader.Model());
    if (model.IsNull())
        return unsupported("missing-step-model", "The reader has no STEP model");

    const auto transferReader = shapeReader.WS()->TransferReader();
    if (transferReader.IsNull())
        return unsupported("missing-transfer-reader", "The STEP work session has no transfer reader");
    const auto oldProcess = transferReader->TransientProcess();
    if (!oldProcess.IsNull() && oldProcess->NbMapped() != 0)
        return unsupported("existing-transfer-bindings", "The reader's transfer process already contains mapped entities",
                           model, oldProcess->Mapped(1));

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

    AssemblyPlan plan(shapeReader, lengthUnit, progress, diagnostic);
    try {
        if (!plan.build()) {
            if (TaskProgress::isAbortRequested(progress))
                return StepPartialPreviewResult::Aborted;

            if (diagnostic)
                diagnostic(plan.failure());
            return StepPartialPreviewResult::Unsupported;
        }
    }
    catch (const Standard_Failure& error) {
        if (TaskProgress::isAbortRequested(progress))
            return StepPartialPreviewResult::Aborted;
        // Preflight has only used its own scratch process. A malformed or
        // unusual graph can still be handled by the ordinary importer.
        return unsupported("occt-preflight-exception",
            std::string("OCCT rejected the preview preflight: ")
                + (error.GetMessageString() ? error.GetMessageString() : "unspecified exception"),
            model, plan.contextEntity());
    }
    catch (const std::exception& error) {
        if (TaskProgress::isAbortRequested(progress))
            return StepPartialPreviewResult::Aborted;
        return unsupported("preflight-exception",
            std::string("Preview preflight failed: ") + error.what(), model, plan.contextEntity());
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
    // The public list API initializes the transfer actor and, on OCCT 7.9+,
    // its shape-fix parameters. An empty, non-null list converts nothing.
    // OCCT's own non-empty TransferList likewise begins once and then calls
    // TransferOne(rec=true) for each product.
    shapeReader.TransferList(new TColStd_HSequenceOfTransient);
    TaskProgress conversionProgress(progress, 80.);
    const auto indicator = makeOccHandle<ProductProgressIndicator>(&conversionProgress);
    Message_ProgressScope conversion(indicator->Start(), "STEP products", int(total));
    std::size_t completed = 0;
    std::size_t ordinal = 0;
    for (int id : plan.leaves()) {
        if (TaskProgress::isAbortRequested(progress) || !conversion.More())
            return StepPartialPreviewResult::Aborted;

        const Product& product = plan.product(id);
        StepProductTiming timing;
        if (productTiming) {
            timing.entityId = model->IdentLabel(product.definition);
            timing.modelIndex = id;
            timing.ordinal = ++ordinal;
            timing.totalProducts = total;
            timing.instances = product.instances.size();
            productTiming(timing);
        }

        auto started = productTiming ? ProfileClock::now() : ProfileClock::time_point();
        indicator->beginProduct(productTiming ? &timing : nullptr);
        bool ok = false;
        try {
            // Keep the recorded result and the original transient-process
            // bindings. TransferEntity additionally calls ShapeResult(), which
            // encodes edge regularity and appends a temporary top-level shape.
            // The final ordinary STEPCAF transfer clears that temporary list
            // and encodes regularity over the complete root again. Defer that
            // work to the unchanged final transfer; a detached preview needs
            // only the converted geometry available directly from its binder.
            ok = transferReader->TransferOne(product.definition, true, conversion.Next()) != 0;
        }
        catch (...) {
            // Message_ProgressScope destruction can issue another Show(). Do
            // not leave it pointing to a product record destroyed by unwind.
            indicator->finishProduct();
            throw;
        }
        indicator->finishProduct();
        if (productTiming)
            timing.transferMs = profileElapsedMs(started);
        timing.transferSucceeded = ok;
        timing.event = StepProductTiming::Event::Completed;
        timing.canceled = TaskProgress::isAbortRequested(progress);
        if (timing.canceled) {
            if (productTiming)
                productTiming(timing);
            return StepPartialPreviewResult::Aborted;
        }
        if (!ok) {
            if (productTiming)
                productTiming(timing);
            continue; // Retain OCCT's normal diagnostics/partial-import policy.
        }

        ++completed;
        if (geometryProgress)
            geometryProgress(completed, total);

        const TopoDS_Shape source = TransferBRep::ShapeResult(
                    transferReader->TransientProcess(), product.definition);
        timing.hasShape = !source.IsNull();
        if (source.IsNull()) {
            if (productTiming)
                productTiming(timing);
            continue;
        }

        // A synchronous callback may mesh the preview. Copy topology, geometry
        // and any existing triangulations so it cannot change the transfer
        // bindings. copyGeom=true makes OCCT deep-copy Poly_Triangulation too.
        if (productTiming)
            started = ProfileClock::now();
        BRepBuilderAPI_Copy copy(source, true, true);
        if (productTiming)
            timing.copyMs = profileElapsedMs(started);
        timing.canceled = TaskProgress::isAbortRequested(progress);
        if (timing.canceled) {
            if (productTiming)
                productTiming(timing);
            return StepPartialPreviewResult::Aborted;
        }

        Reader::PartialShape packet;
        packet.shape = copy.Shape();
        packet.instances = product.instances;
        packet.productId = std::uint64_t(id);
        packet.completedProducts = completed;
        packet.totalProducts = total;
        if (productTiming)
            started = ProfileClock::now();
        const bool published = publish(std::move(packet));
        if (productTiming)
            timing.publishMs = profileElapsedMs(started);
        timing.canceled = !published;
        if (productTiming)
            productTiming(timing);
        if (!published)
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
        const Reader::GeometryProgressCallback&,
        const StepPartialPreviewDiagnosticCallback& diagnostic,
        const StepProductTimingCallback&)
{
    if (diagnostic) {
        StepPartialPreviewDiagnostic info;
        info.code = "unsupported-occt-version";
        info.reason = "Per-product STEP preview requires OCCT 7.8 or later";
        diagnostic(info);
    }
    return StepPartialPreviewResult::Unsupported;
}

} // namespace Mayo::IO::Private

#endif
