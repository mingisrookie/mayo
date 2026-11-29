/****************************************************************************
** Copyright (c) 2016, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#include "gui_document.h"

#include "../base/application.h"
#include "../base/application_item.h"
#include "../base/bnd_utils.h"
#include "../base/caf_utils.h"
#include "../base/cpp_utils.h"
#include "../base/document.h"
#include "../base/math_utils.h"
#include "../base/mesh_preview.h"
#include "../base/tkernel_utils.h"
#include "../graphics/graphics_utils.h"
#include "../gui/gui_application.h"

#include <AIS_ConnectedInteractive.hxx>
#include <AIS_ColoredShape.hxx>
#include <AIS_ViewCube.hxx>
#include <AIS_Trihedron.hxx>
#include <Geom_Axis2Placement.hxx>
#include <Graphic3d_GraphicDriver.hxx>
#include <V3d_TypeOfOrientation.hxx>

#include <gsl/util>
#include <cmath>
#include <chrono>
#include <deque>
#include <utility>

namespace Mayo {

namespace Internal {

static OccHandle<AIS_Trihedron> createOriginTrihedron()
{
    auto axis = makeOccHandle<Geom_Axis2Placement>(gp::XOY());
    auto aisTrihedron = makeOccHandle<AIS_Trihedron>(axis);
    aisTrihedron->SetDatumDisplayMode(Prs3d_DM_WireFrame);
    aisTrihedron->SetDrawArrows(false);
    aisTrihedron->Attributes()->DatumAspect()->LineAspect(Prs3d_DP_XAxis)->SetWidth(2.5);
    aisTrihedron->Attributes()->DatumAspect()->LineAspect(Prs3d_DP_YAxis)->SetWidth(2.5);
    aisTrihedron->Attributes()->DatumAspect()->LineAspect(Prs3d_DP_ZAxis)->SetWidth(2.5);
    aisTrihedron->SetDatumPartColor(Prs3d_DP_XAxis, Quantity_NOC_RED2);
    aisTrihedron->SetDatumPartColor(Prs3d_DP_YAxis, Quantity_NOC_GREEN2);
    aisTrihedron->SetDatumPartColor(Prs3d_DP_ZAxis, Quantity_NOC_BLUE2);
    aisTrihedron->SetLabel(Prs3d_DP_XAxis, "");
    aisTrihedron->SetLabel(Prs3d_DP_YAxis, "");
    aisTrihedron->SetLabel(Prs3d_DP_ZAxis, "");
    //aisTrihedron->SetTextColor(Quantity_NOC_GRAY40);
    aisTrihedron->SetSize(60);
    aisTrihedron->SetTransformPersistence(
        new Graphic3d_TransformPers(Graphic3d_TMF_ZoomPers, axis->Ax2().Location())
    );
    aisTrihedron->Attributes()->SetZLayer(Graphic3d_ZLayerId_Topmost);
    aisTrihedron->SetInfiniteState(true);
    return aisTrihedron;
}

static GuiDocument::GradientBackground& defaultGradientBackground()
{
    static GuiDocument::GradientBackground defaultGradientBackground{
        Quantity_NOC_GRAY50, Quantity_NOC_GRAY60, Aspect_GFM_VER
    };
    return defaultGradientBackground;
}

// Find the Up direction closest to current instead of `upStart`
// NOTE: excerpt from OpenCascade/src/AIS/AIS_ViewCube.cpp
static gp_Dir findClosestUpDirection(const OccHandle<Graphic3d_Camera>& camera, const gp_Dir& upStart)
{
    const gp_Dir newDir = camera->Direction();
    const gp_Ax1 newDirAx1(gp::Origin(), newDir);
    const gp_Dir upArray[] = {
        camera->Up(),
        camera->Up().Rotated(newDirAx1, MathConst::pi / 2.),
        camera->Up().Rotated(newDirAx1, MathConst::pi),
        camera->Up().Rotated(newDirAx1, MathConst::pi * 1.5),
    };

    double bestAngle = Precision::Infinite();
    gp_Dir upBest;
    for (const gp_Dir& up : upArray) {
        const double angle = up.Angle(upStart);
        if (bestAngle > angle) {
            bestAngle = angle;
            upBest = up;
        }
    }

    return upBest;
}

static bool isFiniteBox(const Bnd_Box& box)
{
    if (box.IsVoid() || box.IsOpen())
        return false;

    double xmin, ymin, zmin, xmax, ymax, zmax;
    box.Get(xmin, ymin, zmin, xmax, ymax, zmax);
    for (double value : { xmin, ymin, zmin, xmax, ymax, zmax }) {
        if (!std::isfinite(value) || Precision::IsInfinite(value))
            return false;
    }

    return true;
}

static GraphicsObjectPtr createMeshPreviewProduct(
        const MeshPreview& preview, const std::optional<Quantity_ColorRGBA>& instanceColor = {})
{
    auto object = makeOccHandle<AIS_ColoredShape>(preview.shape);
    object->SetDisplayMode(AIS_Shaded);
    object->SetMaterial(Graphic3d_NOM_PLASTER);
    object->Attributes()->SetAutoTriangulation(false);
    object->Attributes()->SetFaceBoundaryDraw(false);
    const auto& color = instanceColor ? instanceColor : preview.color;
    if (color) {
        object->SetColor(color->GetRGB());
        object->SetTransparency(1. - color->Alpha());
    }

    for (const MeshPreview::FaceStyle& style : preview.faceStyles) {
        object->SetCustomColor(style.face, style.color.GetRGB());
        object->SetCustomTransparency(style.face, 1. - style.color.Alpha());
    }

    // Exact objects arrive over the same triangles. Offset the temporary fill very slightly
    // to avoid z-fighting while the final mapping is being assembled in separate UI ticks.
    object->SetPolygonOffsets(Aspect_POM_Fill, 1.f, 1.f);
    return object;
}

// A resumable depth-first traversal avoids constructing a second complete array of leaf nodes.
static TreeNodeId nextTreeNode(TreeNodeId id, TreeNodeId root, const Tree<TDF_Label>& tree)
{
    if (const TreeNodeId child = tree.nodeChildFirst(id))
        return child;

    while (id != 0 && id != root) {
        if (const TreeNodeId sibling = tree.nodeSiblingNext(id))
            return sibling;

        id = tree.nodeParent(id);
    }

    return 0;
}

} // namespace Internal

struct GuiDocument::ProgressiveLoadingData {
    struct PreviewBatch {
        std::shared_ptr<const MeshPreview> snapshot;
        GraphicsObjectPtr product;
        size_t nextInstance = 0;
    };
    struct EntityMapping {
        TreeNodeId root = 0;
        TreeNodeId nextNode = 0;
    };

    bool active = true;
    bool finishing = false;
    bool userCameraChanged = false;
    bool cameraFitted = false;
    bool everCameraFitted = false;
    OccHandle<Graphic3d_Camera> fittedCamera;
    bool updatesPending = false;
    bool updateRequested = false;
    std::chrono::steady_clock::time_point lastUpdate;
    Bnd_Box viewBounds;
    Bnd_Box previewBounds;
    std::deque<PreviewBatch> previews;
    std::deque<EntityMapping> mappings;
    std::vector<GraphicsObjectPtr> previewObjects;
    std::unordered_map<TDF_Label, GraphicsObjectPtr> products;
    size_t displayedPreviews = 0;
    size_t mappedFinalObjects = 0;
    size_t redrawCount = 0;
    size_t finalRedrawCount = 0;
};

GuiDocument::GuiDocument(const DocumentPtr& doc, GuiApplication* guiApp)
    : m_guiApp(guiApp),
      m_document(doc),
      m_v3dView(m_gfxScene.createV3dView()),
      m_aisOriginTrihedron(Internal::createOriginTrihedron()),
      m_cameraAnimation(new V3dViewCameraAnimation)
{
    Expects(!doc.IsNull());

    this->setViewTrihedronMode(ViewTrihedronMode::AisViewCube);
    this->setViewTrihedronCorner(Aspect_TOTP_LEFT_LOWER);

    //m_v3dView->SetShadingModel(Graphic3d_TypeOfShadingModel_Pbr);
    // 3D view - Configure stats
    m_v3dView->ChangeRenderingParams().CollectedStats = Graphic3d_RenderingParams::PerfCounters_Extended;
    m_v3dView->ChangeRenderingParams().StatsPosition = new Graphic3d_TransformPers(
        Graphic3d_TMF_2d, Aspect_TOTP_RIGHT_UPPER, NCollection_Vec2<int>{20, 20}
    );

    // NOTE
    // Graphic3d_RenderingParams::NbMsaaSamples needs to be set just after an OpenGL context is
    // active, generally after binding to window
    // Can't call Graphic3d_GraphicDriver::InquireLimit(MaxMsaa) here because it needs an
    // OpenGL context

    // NOTE
    // Graphic3d_RenderingParams::IsAntialiasingEnabled is applicable only when Method==Graphic3d_RM_RAYTRACING

    // 3D view - Set gradient background
    m_v3dView->SetBgGradientColors(
        GuiDocument::defaultGradientBackground().color1,
        GuiDocument::defaultGradientBackground().color2,
        GuiDocument::defaultGradientBackground().fillStyle
    );
    //m_v3dView->SetShadingModel(Graphic3d_TOSM_PBR);

    m_cameraAnimation->setView(m_v3dView);

    for (TreeNodeId nodeId : doc->allEntityNodeIds())
        this->mapEntity(nodeId);

    m_gfxScene.signalSelectionChanged.connectSlot(&GuiDocument::onGraphicsSelectionChanged, this);
    m_conns.add(doc->signalEntityAdded.connectSlot(&GuiDocument::onDocumentEntityAdded, this));
    m_conns.add(doc->signalEntityAboutToBeDestroyed.connectSlot(&GuiDocument::onDocumentEntityAboutToBeDestroyed, this));
    m_conns.add(doc->signalLoadingChanged.connectSlot([this](bool loading) {
        if (loading)
            m_sourcePublished = false;
    }));
}

Bnd_Box GuiDocument::graphicsBoundingBox(GraphicsBoundingBoxFlags flags) const
{
    if (flags == GraphicsBoundingBoxFlag::AllGraphics)
        return m_gfxBoundingBox;

    Bnd_Box bndBox;
    // The original document is deliberately unpublished while its worker is busy. Only these
    // detached preview bounds may be used during that phase (including explicit Fit All).
    if (this->isProgressiveLoading())
        BndUtils::add(&bndBox, m_progressive->previewBounds);
    if (!this->isModelPublished())
        return bndBox;

    auto fnIsVisibleTreeNode = [=](TreeNodeId nodeId) {
        return (flags & OnlyVisibleGraphics) == 0 || this->nodeVisibleState(nodeId) == CheckState::On;
    };

    // Retrieve the application items being selected and visible
    auto appSelectionModel = this->guiApplication()->selectionModel();
    std::vector<ApplicationItem> appItems;
    if (flags & OnlySelectedGraphics) {
        for (const ApplicationItem& item : appSelectionModel->selectedItems()) {
            if (item.document() == this->document()
                && (!item.isDocumentTreeNode() || fnIsVisibleTreeNode(item.documentTreeNode().id())))
            {
                appItems.push_back(item);
            }
        }
    }

    // If no application items selected(and visible), then take the whole document
    if (appItems.empty())
        appItems = { ApplicationItem{this->document()} };

    // Helper function to extend main bounding box with each visible graphics object inside tree node
    auto fnAddTreeNodeBndBox = [&](TreeNodeId nodeId) {
        if (fnIsVisibleTreeNode(nodeId)) {
            this->foreachGraphicsObject(nodeId, [&](GraphicsObjectPtr gfxObject) {
                BndUtils::add(&bndBox, GraphicsUtils::AisObject_boundingBox(gfxObject));
            });
        }
    };

    // Iterate over application items to compute main bounding box
    for (const ApplicationItem& item : appItems) {
        const Tree<TDF_Label>& modelTree = item.document()->modelTree();
        if (item.isDocument())
            traverseTree(modelTree, fnAddTreeNodeBndBox);
        else
            traverseTree(item.documentTreeNode().id(), modelTree, fnAddTreeNodeBndBox);
    }

    return bndBox;
}

void GuiDocument::beginProgressiveLoading()
{
    this->cancelProgressiveLoading();
    m_progressive = std::make_unique<ProgressiveLoadingData>();
    m_sourcePublished = false;
}

bool GuiDocument::isProgressiveLoading() const
{
    return m_progressive && m_progressive->active;
}

bool GuiDocument::isModelPublished() const
{
    if (this->isProgressiveLoading())
        return m_sourcePublished;
    return !m_document->isLoading() || m_sourcePublished;
}

void GuiDocument::notifyModelPublished()
{
    if (!m_sourcePublished) {
        m_sourcePublished = true;
        this->signalModelPublished.send();
    }
}

void GuiDocument::addMeshPreview(std::shared_ptr<const MeshPreview> preview)
{
    if (!this->isProgressiveLoading() || m_progressive->finishing
        || !preview || preview->shape.IsNull() || preview->instances.empty())
    {
        return;
    }

    m_progressive->previews.push_back({ std::move(preview), {}, 0 });
}

void GuiDocument::setProgressiveViewBounds(const Bnd_Box& bounds, bool refitIfUnchanged)
{
    if (!this->isProgressiveLoading() || !Internal::isFiniteBox(bounds))
        return;

    auto& loading = *m_progressive;
    if (loading.userCameraChanged && loading.everCameraFitted)
        return;
    if (loading.cameraFitted && refitIfUnchanged && loading.fittedCamera) {
        const auto camera = m_v3dView->Camera();
        const auto& fitted = loading.fittedCamera;
        const bool unchanged = camera->ProjectionType() == fitted->ProjectionType()
                && camera->Eye().IsEqual(fitted->Eye(), Precision::Confusion())
                && camera->Center().IsEqual(fitted->Center(), Precision::Confusion())
                && camera->Up().IsEqual(fitted->Up(), Precision::Angular())
                && std::abs(camera->Scale() - fitted->Scale()) <= Precision::Confusion();
        if (unchanged) {
            loading.cameraFitted = false;
            loading.updatesPending = true;
        }
    }
    if (!loading.cameraFitted)
        loading.viewBounds = bounds;
}

bool GuiDocument::hasPendingMappings() const
{
    if (!this->isProgressiveLoading())
        return false;

    const auto& loading = *m_progressive;
    return !loading.previews.empty() || !loading.mappings.empty()
            || (loading.finishing && !loading.previewObjects.empty());
}

void GuiDocument::endProgressiveLoading()
{
    if (this->isProgressiveLoading()) {
        m_progressive->finishing = true;
        this->notifyModelPublished();
        if (!this->hasPendingMappings())
            m_progressive->active = false;
    }
}

void GuiDocument::cancelProgressiveLoading()
{
    if (!this->isProgressiveLoading())
        return;

    // Cancellation is used when the owning document closes. Do not walk its XDE/model tree:
    // the worker can still own it until the controller has joined the task.
    // Retire the session before invoking OCCT. A failed presentation/context cleanup must not
    // leave the controller endlessly retrying the same preview on every timer tick.
    auto previewObjects = std::move(m_progressive->previewObjects);
    m_progressive->active = false;
    m_progressive->updatesPending = false;
    m_progressive->previews.clear();
    m_progressive->mappings.clear();
    m_progressive->products.clear();
    m_progressive->previewBounds.SetVoid();
    for (const GraphicsObjectPtr& object : previewObjects) {
        try {
            m_gfxScene.eraseObject(object);
        }
        catch (...) {
            // The document is closing; its graphics scene also owns these presentations and
            // will release any object the failing context could not remove individually.
        }
    }

    this->recomputeGraphicsBoundingBox();
    try {
        m_gfxScene.redraw();
    }
    catch (...) {
        // A canceled view must not prevent its document/controller from being closed.
    }
}

size_t GuiDocument::previewDisplayedCount() const
{
    return m_progressive ? m_progressive->displayedPreviews : 0;
}

size_t GuiDocument::finalMappedCount() const
{
    return m_progressive ? m_progressive->mappedFinalObjects : 0;
}

size_t GuiDocument::progressiveRedrawCount() const
{
    return m_progressive ? m_progressive->redrawCount : 0;
}

size_t GuiDocument::progressiveFinalRedrawCount() const
{
    return m_progressive ? m_progressive->finalRedrawCount : 0;
}

void GuiDocument::flushProgressiveUpdates(bool force)
{
    if (!m_progressive || !m_progressive->updatesPending)
        return;

    auto& loading = *m_progressive;
    // The existing preview remains visible while exact presentations and their selection
    // structures are assembled. Repainting both sets between every small mapping batch adds
    // full-scene render work to the critical path, especially on large assemblies/software GL.
    // Only the scheduler is coalesced here: navigation can still redraw the scene directly.
    if (loading.finishing && this->hasPendingMappings())
        return;

    const auto now = std::chrono::steady_clock::now();
    if (!force && loading.updateRequested && now - loading.lastUpdate < std::chrono::milliseconds(50))
        return;

    // Keep mapping batches independent of the render cadence. Software OpenGL redraws can be
    // considerably more expensive than adding a whole batch of presentations to the scene.
    loading.updatesPending = false;
    loading.updateRequested = true;
    loading.lastUpdate = now;
    this->updateProgressiveView();
    this->signalGraphicsBoundingBoxChanged.send(m_gfxBoundingBox);
    ++loading.redrawCount;
    if (loading.finishing)
        ++loading.finalRedrawCount;
    m_gfxScene.redraw();
}

void GuiDocument::updateProgressiveView()
{
    auto& loading = *m_progressive;
    if (!loading.cameraFitted && (!loading.userCameraChanged || !loading.everCameraFitted)) {
        const Bnd_Box& bounds = Internal::isFiniteBox(loading.viewBounds)
                ? loading.viewBounds : m_gfxBoundingBox;
        if (Internal::isFiniteBox(bounds)) {
            GraphicsUtils::V3dView_fitAll(m_v3dView, bounds);
            loading.cameraFitted = true;
            loading.everCameraFitted = true;
            loading.fittedCamera = new Graphic3d_Camera;
            loading.fittedCamera->Copy(m_v3dView->Camera());
        }
    }
}

void GuiDocument::recomputeGraphicsBoundingBox()
{
    m_gfxBoundingBox.SetVoid();
    if (this->isProgressiveLoading())
        BndUtils::add(&m_gfxBoundingBox, m_progressive->previewBounds);

    for (const GraphicsEntity& entity : m_vecGraphicsEntity)
        BndUtils::add(&m_gfxBoundingBox, entity.bndBox);
}

bool GuiDocument::processPendingMappings(double timeBudgetMs, size_t objectLimit)
{
    if (!this->isProgressiveLoading() || objectLimit == 0)
        return false;

    auto& loading = *m_progressive;
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    auto elapsedMs = [&] {
        return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    };
    bool changed = false;
    size_t objectCount = 0;
    size_t nodeCount = 0;
    // An individual OCCT presentation cannot be preempted. The budget is checked between
    // objects/nodes; complex single parts can exceed it, but no entire assembly loop can.
    while (objectCount < objectLimit && nodeCount < 4096
           && (nodeCount == 0 || elapsedMs() < std::max(0., timeBudgetMs)))
    {
        ++nodeCount;
        if (!loading.previews.empty() && !loading.finishing) {
            auto& batch = loading.previews.front();
            const MeshPreview& preview = *batch.snapshot;
            const auto& instance = preview.instances[batch.nextInstance++];
            if (!batch.product)
                batch.product = Internal::createMeshPreviewProduct(preview);

            GraphicsObjectPtr product = instance.color
                    ? Internal::createMeshPreviewProduct(preview, instance.color) : batch.product;
            GraphicsObjectPtr object = GraphicsUtils::AisObject_createConnected(product, instance.location);
            object->SetDisplayMode(AIS_Shaded);
            object->Attributes()->SetAutoTriangulation(false);
            m_gfxScene.addObject(object, GraphicsScene::AddObjectDisableSelectionMode);
            const Bnd_Box bounds = GraphicsUtils::AisObject_boundingBox(object);
            if (Internal::isFiniteBox(bounds)) {
                BndUtils::add(&loading.previewBounds, bounds);
                BndUtils::add(&m_gfxBoundingBox, bounds);
            }

            loading.previewObjects.push_back(object);
            ++loading.displayedPreviews;
            ++objectCount;
            changed = true;
            if (batch.nextInstance == preview.instances.size())
                loading.previews.pop_front();
        }
        else if (!loading.mappings.empty()) {
            if (!m_sourcePublished)
                break;
            auto& mapping = loading.mappings.front();
            const TreeNodeId node = mapping.nextNode;
            const auto& tree = m_document->modelTree();
            GraphicsEntity* entity = this->findGraphicsEntity(mapping.root);
            if (!entity || tree.nodeData(node).IsNull()) {
                loading.mappings.pop_front();
                continue;
            }

            m_mapTreeNodeCheckState.try_emplace(node, this->nodeVisibleState(node));
            if (tree.nodeIsLeaf(node)) {
                const TDF_Label label = tree.nodeData(node);
                GraphicsObjectPtr product = CppUtils::findValue(label, loading.products);
                if (!product) {
                    product = m_guiApp->createGraphicsObject(label);
                    if (product)
                        loading.products.emplace(label, product);
                }

                const size_t previousSize = entity->vecObject.size();
                if (product)
                    this->mapLeafTreeNode(node, product, entity);

                if (entity->vecObject.size() != previousSize) {
                    auto& object = entity->vecObject.back();
                    m_gfxScene.addObject(object.ptr, GraphicsScene::AddObjectDisableSelectionMode);
                    auto driver = GraphicsObjectDriver::get(object.ptr);
                    if (driver)
                        driver->applyDisplayMode(object.ptr, this->activeDisplayMode(driver));

                    object.bndBox = GraphicsUtils::AisObject_boundingBox(object.ptr);
                    object.trsfOriginal = m_gfxScene.objectTransformation(object.ptr);
                    BndUtils::add(&entity->bndBox, object.bndBox);
                    BndUtils::add(&m_gfxBoundingBox, object.bndBox);
                    if (this->nodeVisibleState(node) == CheckState::Off)
                        m_gfxScene.setObjectVisible(object.ptr, false);

                    // Source ownership has already been handed back before
                    // mappings are processed. Each exact occurrence becomes
                    // selectable as soon as its presentation is available.
                    m_gfxScene.activateObjectSelection(object.ptr, 0);
                    m_gfxScene.setOwnerSelected(object.ptr->GlobalSelOwner(),
                        this->isNodeSelectedByApplication(this->nodeFromGraphicsObject(object.ptr)));
                    ++loading.mappedFinalObjects;
                    ++objectCount;
                    changed = true;
                }
            }

            mapping.nextNode = Internal::nextTreeNode(node, mapping.root, tree);
            if (mapping.nextNode == 0)
                loading.mappings.pop_front();
        }
        else if (loading.finishing && !loading.previews.empty()) {
            // Final geometry is ready. Discard unused previews one at a time instead of
            // creating a temporary presentation which would immediately be removed again.
            loading.previews.pop_front();
            ++objectCount;
        }
        else if (loading.finishing && !loading.previewObjects.empty()) {
            m_gfxScene.eraseObject(loading.previewObjects.back());
            loading.previewObjects.pop_back();
            ++objectCount;
            changed = true;
        }
        else {
            break;
        }
    }

    if (changed)
        loading.updatesPending = true;

    if (loading.finishing && !this->hasPendingMappings()) {
        loading.active = false;
        loading.previewBounds.SetVoid();
        loading.products.clear();
        this->recomputeGraphicsBoundingBox();
        loading.updatesPending = true;
        this->flushProgressiveUpdates(true);
    }
    else
        this->flushProgressiveUpdates();

    return changed;
}

void GuiDocument::setDevicePixelRatio(double ratio)
{
    if (MathUtils::fuzzyEqual(m_devicePixelRatio, ratio))
        return;

    m_devicePixelRatio = ratio;
    switch (m_viewTrihedronMode) {
    case ViewTrihedronMode::None: {
        break;
    }
    case ViewTrihedronMode::V3dViewZBuffer: {
        this->v3dViewTrihedronDisplay(m_viewTrihedronCorner);
        break;
    }
    case ViewTrihedronMode::AisViewCube: {
        this->configureViewCubeSizes();
        if (m_aisViewCube)
            m_gfxScene.recomputeObjectPresentation(m_aisViewCube);
        break;
    }
    } // endswitch
}

GuiDocument::~GuiDocument()
{
    delete m_cameraAnimation;
    // IMPORTANT
    //    Calling V3d_View::Remove() here avoids TKOpenGl error "wglMakeCurrent() has failed"
    m_v3dView->Remove();
}

Document::Identifier GuiDocument::documentIdentifier() const
{
    return m_document ? m_document->identifier() : -1;
}

Document::Identifier GuiDocument::documentIdentifier(const GuiDocument* guiDoc)
{
    return guiDoc ? guiDoc->documentIdentifier() : -1;
}

void GuiDocument::foreachGraphicsObject(
        TreeNodeId nodeId, const std::function<void (GraphicsObjectPtr)>& fn
    ) const
{
    if (!fn)
        return;

    const Tree<TDF_Label>& docModelTree = m_document->modelTree();
    const GraphicsEntity* ptrItem = this->findGraphicsEntity(docModelTree.nodeRoot(nodeId));
    if (!ptrItem)
        return;

    // The unmerged tree also exposes a product row under each occurrence.
    // Graphics are keyed by the occurrence, so selecting that leaf row must
    // still select only its own placed instance.
    if (docModelTree.nodeIsLeaf(nodeId)
            && ptrItem->mapTreeNodeGfxObject.find(nodeId) == ptrItem->mapTreeNodeGfxObject.end()) {
        const TreeNodeId parent = docModelTree.nodeParent(nodeId);
        if (parent != 0 && XCaf::isShapeReference(docModelTree.nodeData(parent)))
            nodeId = parent;
    }
    traverseTree(nodeId, docModelTree, [&](TreeNodeId id) {
        GraphicsObjectPtr gfxObject = CppUtils::findValue(id, ptrItem->mapTreeNodeGfxObject);
        if (gfxObject)
            fn(gfxObject);
    });
}

TreeNodeId GuiDocument::nodeFromGraphicsObject(const GraphicsObjectPtr& gfxObject) const
{
    if (!gfxObject)
        return 0;

    for (const GraphicsEntity& gfxEntity: m_vecGraphicsEntity) {
        auto it = gfxEntity.mapGfxObjectTreeNode.find(gfxObject);
        if (it != gfxEntity.mapGfxObjectTreeNode.cend())
            return it->second;
    }

    return 0;
}

void GuiDocument::toggleNodeSelected(TreeNodeId nodeId)
{
    this->foreachGraphicsObject(nodeId, [=](GraphicsObjectPtr gfxObject) {
        m_gfxScene.toggleOwnerSelected(gfxObject->GlobalSelOwner());
    });
}

void GuiDocument::setNodeSelected(TreeNodeId nodeId, bool on)
{
    this->foreachGraphicsObject(nodeId, [=](GraphicsObjectPtr gfxObject) {
        m_gfxScene.setOwnerSelected(gfxObject->GlobalSelOwner(), on);
    });
}

bool GuiDocument::isNodeSelectedByApplication(TreeNodeId nodeId) const
{
    if (!this->isModelPublished() || nodeId == 0)
        return false;
    const auto* selection = m_guiApp->selectionModel();
    const auto& tree = m_document->modelTree();
    for (const ApplicationItem& item : selection->selectedItems()) {
        if (!item.isDocumentTreeNode() || item.document() != m_document)
            continue;
        TreeNodeId selectedNode = item.documentTreeNode().id();
        if (tree.nodeIsLeaf(selectedNode)) {
            const TreeNodeId parent = tree.nodeParent(selectedNode);
            if (parent != 0 && XCaf::isShapeReference(tree.nodeData(parent)))
                selectedNode = parent;
        }
        for (TreeNodeId ancestor = nodeId; ancestor != 0; ancestor = tree.nodeParent(ancestor)) {
            if (ancestor == selectedNode)
                return true;
        }
    }
    return false;
}

void GuiDocument::synchronizeNodeSelection(TreeNodeId nodeId)
{
    if (!this->isModelPublished())
        return;
    this->foreachGraphicsObject(nodeId, [&](GraphicsObjectPtr object) {
        m_gfxScene.setOwnerSelected(object->GlobalSelOwner(),
            this->isNodeSelectedByApplication(this->nodeFromGraphicsObject(object)));
    });
}

int GuiDocument::activeDisplayMode(const GraphicsObjectDriverPtr& driver) const
{
    if (!driver)
        return -1;

    auto itDriver = m_mapGfxDriverDisplayMode.find(driver);
    if (itDriver != m_mapGfxDriverDisplayMode.cend())
        return itDriver->second;
    else
        return driver->defaultDisplayMode();
}

void GuiDocument::setActiveDisplayMode(const GraphicsObjectDriverPtr& driver, int mode)
{
    if (!driver)
        return;

    if (this->activeDisplayMode(driver) == mode)
        return;

    m_mapGfxDriverDisplayMode.insert_or_assign(driver, mode);
    for (const TreeNodeId entityNodeId : m_document->modelTree().roots()) {
        this->foreachGraphicsObject(entityNodeId, [&](GraphicsObjectPtr object) {
            if (GraphicsObjectDriver::get(object) == driver)
                driver->applyDisplayMode(object, mode);
        });
    }
}

CheckState GuiDocument::nodeVisibleState(TreeNodeId nodeId) const
{
    auto itFound = m_mapTreeNodeCheckState.find(nodeId);
    if (itFound != m_mapTreeNodeCheckState.cend())
        return itFound->second;

    // Newly published tree nodes are visible by default even before their graphics are mapped.
    // A hidden ancestor remains authoritative for leaves which arrive in a later timer tick.
    if (this->isProgressiveLoading()) {
        const auto& tree = m_document->modelTree();
        if (!tree.nodeData(nodeId).IsNull() && this->findGraphicsEntity(tree.nodeRoot(nodeId))) {
            for (TreeNodeId parent = tree.nodeParent(nodeId); parent != 0; parent = tree.nodeParent(parent)) {
                auto itParent = m_mapTreeNodeCheckState.find(parent);
                if (itParent != m_mapTreeNodeCheckState.end() && itParent->second == CheckState::Off)
                    return CheckState::Off;
            }

            return CheckState::On;
        }
    }

    return CheckState::Off;
}

void GuiDocument::setNodeVisible(TreeNodeId nodeId, bool on)
{
    auto itNode = m_mapTreeNodeCheckState.find(nodeId);
    if (itNode == m_mapTreeNodeCheckState.end() && this->isProgressiveLoading()
        && !m_document->modelTree().nodeData(nodeId).IsNull())
    {
        itNode = m_mapTreeNodeCheckState.emplace(nodeId, this->nodeVisibleState(nodeId)).first;
    }

    if (itNode == m_mapTreeNodeCheckState.end())
        return; // Error: unknown tree node

    const CheckState nodeVisibleState = on ? CheckState::On : CheckState::Off;
    if (itNode->second == nodeVisibleState)
        return; // Same visible state

    // Helper data/function to keep track of all the nodes whose visibility state is altered
    std::unordered_map<TreeNodeId, CheckState> mapNodeIdVisibleState;
    auto fnSetNodeVisibleState = [&](TreeNodeId id, CheckState state) {
        auto it = m_mapTreeNodeCheckState.find(id);
        if (it == m_mapTreeNodeCheckState.cend()) {
            m_mapTreeNodeCheckState[id] = state;
            mapNodeIdVisibleState[id] = state;
        }
        else if (it->second != state) {
            it->second = state;
            mapNodeIdVisibleState[id] = state;
        }
    };

    // Recursive show/hide of the input node graphics
    const Tree<TDF_Label>& docModelTree = m_document->modelTree();
    traverseTree(nodeId, docModelTree , [=](TreeNodeId id) {
        fnSetNodeVisibleState(id, nodeVisibleState);
    });
    this->foreachGraphicsObject(nodeId, [=](GraphicsObjectPtr gfxObject) {
        GraphicsUtils::AisObject_setVisible(gfxObject, on);
    });

    // Keep selection state of the input node: in case the node graphics are "shown" back again then
    // AIS object selection status is lost
    const ApplicationItem appItem({ m_document, nodeId });
    bool isAppItemSelected = m_guiApp->selectionModel()->isSelected(appItem);
    if (!isAppItemSelected) { // Check if a parent is selected
        TreeNodeId parentId = docModelTree.nodeParent(nodeId);
        while (parentId != 0 && !isAppItemSelected) {
            const ApplicationItem parentAppItem({ m_document, parentId });
            isAppItemSelected = m_guiApp->selectionModel()->isSelected(parentAppItem);
            parentId = docModelTree.nodeParent(parentId);
        }
    }

    if (on && isAppItemSelected)
        this->setNodeSelected(nodeId, true);

    // Keep selection state of input node children
    traverseTree(nodeId, docModelTree, [=](TreeNodeId childNodeId) {
        if (childNodeId != nodeId) {
            const ApplicationItem childAppItem({ m_document, childNodeId });
            const bool isChildNodeSelected = m_guiApp->selectionModel()->isSelected(childAppItem);
            if (on && isChildNodeSelected)
                this->setNodeSelected(childNodeId, true);
        }
    });

    // Parent nodes check state
    TreeNodeId parentId = docModelTree.nodeParent(nodeId);
    while (parentId != 0) {
        int childCount = 0;
        int checkedCount = 0;
        int uncheckedCount = 0;
        visitDirectChildren(parentId, docModelTree, [&](TreeNodeId id) {
            ++childCount;
            const CheckState childState = this->nodeVisibleState(id);
            if (childState == CheckState::On)
                ++checkedCount;
            else if (childState == CheckState::Off)
                ++uncheckedCount;
        });
        CheckState parentVisibleState = CheckState::Partially;
        if (checkedCount == childCount)
            parentVisibleState = CheckState::On;
        else if (uncheckedCount == childCount)
            parentVisibleState = CheckState::Off;

        fnSetNodeVisibleState(parentId, parentVisibleState);
        parentId = docModelTree.nodeParent(parentId);
    }

    // Notify all node visibility changes
    if (!mapNodeIdVisibleState.empty())
        this->signalNodesVisibilityChanged.send(mapNodeIdVisibleState);
}

void GuiDocument::setExplodingFactor(double t)
{
    Expects(0. <= t && t <= 1.);

    m_explodingFactor = t;
    for (const GraphicsEntity& entity : m_vecGraphicsEntity)
        applyExplodingFactor(entity, t);

    m_gfxScene.redraw();
}

bool GuiDocument::isOriginTrihedronVisible() const
{
    return m_gfxScene.isObjectVisible(m_aisOriginTrihedron);
}

void GuiDocument::toggleOriginTrihedronVisibility()
{
    const bool visible = !this->isOriginTrihedronVisible();
    m_gfxScene.setObjectVisible(m_aisOriginTrihedron, visible);
    this->signalOriginTrihedronVisibilityToggled.send(visible);
}

bool GuiDocument::processAction(const GraphicsOwnerPtr& gfxOwner)
{
    if (!gfxOwner)
        return false;

    auto viewCubeOwner = OccHandle<AIS_ViewCubeOwner>::DownCast(gfxOwner);
    if (viewCubeOwner) {
        this->setViewCameraOrientation(viewCubeOwner->MainOrientation(), ViewOrientationFlag_All);
        return true;
    }

    return false;
}

bool GuiDocument::processViewMouseClick(Aspect_VKeyMouse button)
{
    if (button != Aspect_VKeyMouse_LeftButton)
        return false;
    if (this->processAction(m_gfxScene.currentHighlightedOwner()))
        return true;
    if (!this->isModelPublished())
        return false;
    m_gfxScene.select();
    return true;
}

void GuiDocument::notifyUserCameraChange()
{
    if (this->isProgressiveLoading())
        m_progressive->userCameraChanged = true;
}

void GuiDocument::setViewCameraOrientation(V3d_TypeOfOrientation projection, ViewOrientationFlags flags)
{
    this->notifyUserCameraChange();
    if (this->isProgressiveLoading() && !m_progressive->everCameraFitted) {
        // Before the first geometry there is nothing to animate or fit. Keep
        // the requested direction immediately; the first geometry still gets
        // one fit, without a pending animation later overwriting its scale.
        this->stopViewCameraAnimation();
        const gp_Dir upStart = m_v3dView->Camera()->Up();
        m_v3dView->SetProj(projection);
        if (flags & ViewOrientationFlag_FindClosestUp)
            m_v3dView->Camera()->SetUp(Internal::findClosestUpDirection(m_v3dView->Camera(), upStart));
        m_gfxScene.redraw();
        return;
    }
    this->runViewCameraAnimation([=](OccHandle<V3d_View> view) {
        view->SetProj(projection);
        if (flags & ViewOrientationFlag_FindClosestUp) {
            const gp_Dir& upStart = m_cameraAnimation->cameraStart()->Up();
            view->Camera()->SetUp(Internal::findClosestUpDirection(view->Camera(), upStart));
        }

        if (flags & ViewOrientationFlag_FitAll) {
            GraphicsUtils::V3dView_fitAll(
                view, this->graphicsBoundingBox(OnlySelectedGraphics | OnlyVisibleGraphics)
            );
        }
    });
}

void GuiDocument::runViewCameraAnimation(const V3dViewCameraAnimation::ViewFunction& fnViewChange)
{
    m_cameraAnimation->configureCameraChange(fnViewChange);
    m_cameraAnimation->start();
}

void GuiDocument::stopViewCameraAnimation()
{
    m_cameraAnimation->stop();
}

void GuiDocument::setViewTrihedronMode(ViewTrihedronMode mode)
{
    if (mode == m_viewTrihedronMode)
        return;

    auto fnViewCubeSetVisible = [&](bool on) {
        m_gfxScene.setObjectVisible(m_aisViewCube, on);
    };

    switch (mode) {
    case ViewTrihedronMode::None: {
        m_v3dView->TriedronErase();
        fnViewCubeSetVisible(false);
        break;
    }
    case ViewTrihedronMode::V3dViewZBuffer: {
        this->v3dViewTrihedronDisplay(m_viewTrihedronCorner);
        fnViewCubeSetVisible(false);
        break;
    }
    case ViewTrihedronMode::AisViewCube: {
        if (m_aisViewCube.IsNull()) {
            auto aisViewCube = makeOccHandle<AIS_ViewCube>();
            m_aisViewCube = aisViewCube;
            aisViewCube->SetBoxColor(Quantity_NOC_GRAY75);
            //aisViewCube->SetFixedAnimationLoop(false);
            aisViewCube->SetAxesLabels("", "", "");
            this->configureViewCubeSizes();
            m_gfxScene.addObject(aisViewCube);
            //aisViewCube->Attributes()->DatumAspect()->LineAspect(Prs3d_DP_XAxis)->SetColor(Quantity_NOC_RED2);
            const OccHandle<Prs3d_DatumAspect>& datumAspect = aisViewCube->Attributes()->DatumAspect();
            datumAspect->ShadingAspect(Prs3d_DP_XAxis)->SetColor(Quantity_NOC_RED2);
            datumAspect->ShadingAspect(Prs3d_DP_YAxis)->SetColor(Quantity_NOC_GREEN2);
            datumAspect->ShadingAspect(Prs3d_DP_ZAxis)->SetColor(Quantity_NOC_BLUE2);
        }

        m_v3dView->TriedronErase();
        fnViewCubeSetVisible(true);
        break;
    }
    } // endswitch

    m_viewTrihedronMode = mode;
    this->signalViewTrihedronModeChanged.send(mode);
}

void GuiDocument::setViewTrihedronCorner(Aspect_TypeOfTriedronPosition corner)
{
    if (corner == m_viewTrihedronCorner)
        return;

    switch (m_viewTrihedronMode) {
    case ViewTrihedronMode::None: {
        break; // Nothing to do
    }
    case ViewTrihedronMode::V3dViewZBuffer: {
        this->v3dViewTrihedronDisplay(corner);
        break;
    }
    case ViewTrihedronMode::AisViewCube: {
        if (m_aisViewCube)
            m_aisViewCube->TransformPersistence()->SetCorner2d(corner);

        break;
    }
    } // endswitch

    m_viewTrihedronCorner = corner;
    this->signalViewTrihedronCornerChanged.send(corner);
}

int GuiDocument::aisViewCubeBoundingSize() const
{
    if (!m_aisViewCube)
        return 0;

    auto hnd = OccHandle<AIS_ViewCube>::DownCast(m_aisViewCube);
    auto size =
        2 * (hnd->Size()
             + hnd->BoxFacetExtension()
             + hnd->BoxEdgeGap()
             + hnd->BoxEdgeMinSize()
             + hnd->BoxCornerMinSize()
             + hnd->RoundRadius()
            )
        + hnd->AxesPadding()
        + hnd->FontHeight()
    ;
    return std::lround(size);
}

bool GuiDocument::isAisViewCubeObject(const GraphicsObjectPtr& gfxObject)
{
    return !OccHandle<AIS_ViewCube>::DownCast(gfxObject).IsNull();
}

const GuiDocument::GradientBackground& GuiDocument::defaultGradientBackground()
{
    return Internal::defaultGradientBackground();
}

void GuiDocument::setDefaultGradientBackground(const GradientBackground& gradientBkgnd)
{
    Internal::defaultGradientBackground() = gradientBkgnd;
}

void GuiDocument::onDocumentEntityAdded(TreeNodeId entityTreeNodeId)
{
    if (this->isProgressiveLoading()) {
        if (this->findGraphicsEntity(entityTreeNodeId))
            return;

        GraphicsEntity entity;
        entity.treeNodeId = entityTreeNodeId;
        m_vecGraphicsEntity.push_back(std::move(entity));
        m_mapTreeNodeCheckState.try_emplace(entityTreeNodeId, CheckState::On);
        m_progressive->mappings.push_back({ entityTreeNodeId, entityTreeNodeId });
        return;
    }

    this->mapEntity(entityTreeNodeId);
    BndUtils::add(&m_gfxBoundingBox, m_vecGraphicsEntity.back().bndBox);
    GraphicsUtils::V3dView_fitAll(m_v3dView, this->graphicsBoundingBox(OnlySelectedGraphics | OnlyVisibleGraphics));
    this->signalGraphicsBoundingBoxChanged.send(m_gfxBoundingBox);
}

void GuiDocument::onDocumentEntityAboutToBeDestroyed(TreeNodeId entityTreeNodeId)
{
    if (this->isProgressiveLoading()) {
        auto& mappings = m_progressive->mappings;
        mappings.erase(std::remove_if(mappings.begin(), mappings.end(), [=](const auto& mapping) {
            return mapping.root == entityTreeNodeId;
        }), mappings.end());
    }

    this->unmapEntity(entityTreeNodeId);
    // Recompute bounding box
    this->recomputeGraphicsBoundingBox();

    this->signalGraphicsBoundingBoxChanged.send(m_gfxBoundingBox);
}

void GuiDocument::onGraphicsSelectionChanged()
{
    if (!this->isModelPublished())
        return;
    m_guiApp->connectApplicationItemSelectionChanged(false);
    auto _ = gsl::finally([=]{ m_guiApp->connectApplicationItemSelectionChanged(true); });

    ApplicationItemSelectionModel* appSelectionModel = m_guiApp->selectionModel();
    std::vector<ApplicationItem> vecSelected;
    m_gfxScene.foreachSelectedOwner([&](const GraphicsOwnerPtr& gfxOwner) {
        auto gfxObject = GraphicsObjectPtr::DownCast(
            gfxOwner ? gfxOwner->Selectable() : OccHandle<SelectMgr_SelectableObject>()
        );
        const TreeNodeId nodeId = this->nodeFromGraphicsObject(gfxObject);
        if (nodeId != 0) {
            const ApplicationItem appItem({ m_document, nodeId });
            if (std::find(vecSelected.begin(), vecSelected.end(), appItem) == vecSelected.end())
                vecSelected.push_back(appItem);
        }
    });

    for (const ApplicationItem& appItem : appSelectionModel->selectedItems()) {
        if (appItem.document() != m_document)
            vecSelected.push_back(appItem);
    }
    appSelectionModel->replace(vecSelected);
}

void GuiDocument::mapLeafTreeNode(
        TreeNodeId leafNodeId, GraphicsObjectPtr gfxProduct, GraphicsEntity* gfxEntity
    )
{
    if (!gfxEntity)
        return;

    const Tree<TDF_Label>& docModelTree = m_document->modelTree();

    if (!docModelTree.nodeIsRoot(leafNodeId)) {
        const auto parentNodeId = docModelTree.nodeParent(leafNodeId);
        const auto parentNodeLabel = docModelTree.nodeData(parentNodeId);
        if (XCaf::isShapeReference(parentNodeLabel) && m_document->xcaf().hasShapeColor(parentNodeLabel)) {
            // Parent node is a reference and it redefines color attribute, so the graphics can't be
            // shared with the product
            auto gfxObject = m_guiApp->createGraphicsObject(parentNodeLabel);
            if (!gfxObject)
                return;

            const auto grandParentNodeId = docModelTree.nodeParent(parentNodeId);
            const auto locGrandParentShape = XCaf::shapeAbsoluteLocation(docModelTree, grandParentNodeId);
            gfxObject->SetLocalTransformation(locGrandParentShape);
            gfxEntity->vecObject.emplace_back(gfxObject);
        }
        else {
            auto gfxInstance = GraphicsUtils::AisObject_createConnected(
                gfxProduct, XCaf::shapeAbsoluteLocation(docModelTree, leafNodeId)
            );
            gfxInstance->SetDisplayMode(gfxProduct->DisplayMode());
            gfxInstance->Attributes()->SetFaceBoundaryDraw(gfxProduct->Attributes()->FaceBoundaryDraw());
            gfxInstance->SetOwner(gfxProduct->GetOwner());
            gfxEntity->vecObject.emplace_back(gfxInstance);
        }

        if (XCaf::isShapeReference(parentNodeLabel))
            leafNodeId = docModelTree.nodeParent(leafNodeId);
    }
    else {
        gfxEntity->vecObject.emplace_back(gfxProduct);
    }

    const GraphicsEntity::Object& lastGfxObject = gfxEntity->vecObject.back();
    gfxEntity->mapTreeNodeGfxObject.insert({ leafNodeId, lastGfxObject.ptr });
    gfxEntity->mapGfxObjectTreeNode.insert({ lastGfxObject.ptr, leafNodeId });
}

void GuiDocument::mapEntity(TreeNodeId entityTreeNodeId)
{
    const Tree<TDF_Label>& docModelTree = m_document->modelTree();

    GraphicsEntity gfxEntity;
    gfxEntity.treeNodeId = entityTreeNodeId;

    std::unordered_map<TDF_Label, GraphicsObjectPtr> mapLabelGfxProduct;
    traverseTree(entityTreeNodeId, docModelTree, [&](TreeNodeId id) {
        if (docModelTree.nodeIsLeaf(id)) {
            const TDF_Label nodeLabel = docModelTree.nodeData(id);
            GraphicsObjectPtr gfxProduct = CppUtils::findValue(nodeLabel, mapLabelGfxProduct);
            if (!gfxProduct) {
                gfxProduct = m_guiApp->createGraphicsObject(nodeLabel);
                if (gfxProduct)
                    mapLabelGfxProduct.insert({ nodeLabel, gfxProduct });
            }

            if (gfxProduct)
                this->mapLeafTreeNode(id, gfxProduct, &gfxEntity);
        }
    });

    for (const GraphicsEntity::Object& object : gfxEntity.vecObject) {
        m_gfxScene.addObject(object.ptr);
        auto driver = GraphicsObjectDriver::get(object.ptr);
        if (driver)
            driver->applyDisplayMode(object.ptr, this->activeDisplayMode(driver));
    }

    for (GraphicsEntity::Object& object : gfxEntity.vecObject) {
        object.bndBox = GraphicsUtils::AisObject_boundingBox(object.ptr);
        object.trsfOriginal = m_gfxScene.objectTransformation(object.ptr);
        BndUtils::add(&gfxEntity.bndBox, object.bndBox);
    }

    if (!MathUtils::fuzzyIsNull(m_explodingFactor))
        this->applyExplodingFactor(gfxEntity, m_explodingFactor);

    m_gfxScene.redraw();

    traverseTree(entityTreeNodeId, docModelTree, [=](TreeNodeId id) {
        m_mapTreeNodeCheckState.insert({ id, CheckState::On });
    });

    m_vecGraphicsEntity.push_back(std::move(gfxEntity));
}

void GuiDocument::unmapEntity(TreeNodeId entityTreeNodeId)
{
    {   // Delete entity graphics
        const GraphicsEntity* ptrItem = this->findGraphicsEntity(entityTreeNodeId);
        if (!ptrItem)
            return;

        for (const GraphicsEntity::Object& object : ptrItem->vecObject)
            m_gfxScene.eraseObject(object.ptr);

        const auto indexItem = ptrItem - &m_vecGraphicsEntity.front();
        m_vecGraphicsEntity.erase(m_vecGraphicsEntity.begin() + indexItem);
        m_gfxScene.redraw();
    }

    traverseTree(entityTreeNodeId, m_document->modelTree(), [=](TreeNodeId id) {
        m_mapTreeNodeCheckState.erase(id);
    });
}

const GuiDocument::GraphicsEntity* GuiDocument::findGraphicsEntity(TreeNodeId entityTreeNodeId) const
{
    auto itFound = std::find_if(
        m_vecGraphicsEntity.cbegin(),
        m_vecGraphicsEntity.cend(),
        [=](const GraphicsEntity& item) { return item.treeNodeId == entityTreeNodeId; }
    );
    return itFound != m_vecGraphicsEntity.cend() ? &(*itFound) : nullptr;
}

GuiDocument::GraphicsEntity* GuiDocument::findGraphicsEntity(TreeNodeId entityTreeNodeId)
{
    return const_cast<GraphicsEntity*>(std::as_const(*this).findGraphicsEntity(entityTreeNodeId));
}

void GuiDocument::applyExplodingFactor(const GraphicsEntity& entity, double t)
{
    const gp_Pnt entityCenter = BndBoxCoords::get(entity.bndBox).center();
    for (const GraphicsEntity::Object& object : entity.vecObject) {
        const gp_Vec vecDirection(entityCenter, BndBoxCoords::get(object.bndBox).center());
        gp_Trsf trsfMove;
        trsfMove.SetTranslation(2 * t * vecDirection);
        m_gfxScene.setObjectTransformation(object.ptr, trsfMove * object.trsfOriginal);
    }
}

void GuiDocument::v3dViewTrihedronDisplay(Aspect_TypeOfTriedronPosition corner)
{
    const double scale = 0.075 * m_devicePixelRatio;
    m_v3dView->TriedronDisplay(corner, Quantity_NOC_GRAY50, scale, V3d_ZBUFFER);
}

void GuiDocument::configureViewCubeSizes()
{
    const int viewCubePxSize = 64;
    const int viewCubePxFontHeight = 12;
    const int viewCubePxOffsetXY = 90;

    auto viewCube = OccHandle<AIS_ViewCube>::DownCast(m_aisViewCube);
    if (viewCube) {
        viewCube->SetSize(viewCubePxSize * m_devicePixelRatio, true/*adaptOtherParams*/);
        viewCube->SetFontHeight(viewCubePxFontHeight * m_devicePixelRatio);
        const int offsetXY = std::lround(viewCubePxOffsetXY * m_devicePixelRatio);
        viewCube->SetTransformPersistence(
            makeOccHandle<Graphic3d_TransformPers>(
                Graphic3d_TMF_TriedronPers,
                m_viewTrihedronCorner,
                NCollection_Vec2<int>{offsetXY, offsetXY}
            )
        );
    }
}

} // namespace Mayo
