/****************************************************************************
** Copyright (c) 2016, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#pragma once

#include "../base/document.h"
#include "../base/global.h"
#include "../base/signal.h"
#include "../graphics/graphics_object_driver.h"
#include "../graphics/graphics_scene.h"
#include "../graphics/graphics_view_ptr.h"
#include "v3d_view_camera_animation.h"

#include <Aspect_TypeOfTriedronPosition.hxx>
#include <Aspect_VKey.hxx>
#include <Bnd_Box.hxx>
#include <V3d_View.hxx>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

namespace Mayo {

class GuiApplication;
class V3dViewCameraAnimation;
struct MeshPreview;

// Provides the link between Base::Document and graphical representations(called "graphics objects")
class GuiDocument {
public:
    // Applicable flags for function graphicsBoundingBox()
    enum GraphicsBoundingBoxFlag {
        AllGraphics = 0xFF,
        OnlyVisibleGraphics = 0x01,
        OnlySelectedGraphics = 0x02
    };
    using GraphicsBoundingBoxFlags = unsigned;

    // Constructor & destructor
    GuiDocument(const DocumentPtr& doc, GuiApplication* guiApp);
    ~GuiDocument();

    // GuiDocument objects are not copyable
    GuiDocument(const GuiDocument&) = delete;
    GuiDocument& operator=(const GuiDocument&) = delete;

    // Gets the base document linked to
    const DocumentPtr& document() const { return m_document; }
    Document::Identifier documentIdentifier() const;
    static Document::Identifier documentIdentifier(const GuiDocument* guiDoc);

    // Gets the owning GuiApplication object
    GuiApplication* guiApplication() const { return m_guiApp; }

    // Gets the main 3D graphics view
    const OccHandle<V3d_View>& v3dView() const { return m_v3dView; }
    GraphicsViewPtr graphicsView() { return GraphicsViewPtr{ &m_gfxScene, m_v3dView }; }

    // Gets the graphics scene, container of all document's graphics objects
    GraphicsScene* graphicsScene() { return &m_gfxScene; }

    // Returns the bounding box of all graphics objects satisfying `flags`
    Bnd_Box graphicsBoundingBox(GraphicsBoundingBoxFlags flags = AllGraphics) const;

    // Progressive loading is driven by the application's UI timer. Every method below must be
    // called on the UI thread. Preview snapshots contain detached mesh topology only; the source
    // document must not publish entity nodes until its worker has finished modifying the shapes.
    void beginProgressiveLoading();
    bool isProgressiveLoading() const;
    // True only after the importer has handed source-document ownership back
    // to the UI. This can precede completion of budgeted presentation mapping.
    bool isModelPublished() const;
    // Call at the source-document handoff, before publishing entity nodes.
    // Both progressive and regular imports use this ownership boundary.
    void notifyModelPublished();
    void addMeshPreview(std::shared_ptr<const MeshPreview> preview);
    // Once final bounds become available, refit only if the user has not changed
    // the camera since the first partial-product fit.
    void setProgressiveViewBounds(const Bnd_Box& bounds, bool refitIfUnchanged = false);
    bool processPendingMappings(double timeBudgetMs = 8., size_t objectLimit = 32);
    bool hasPendingMappings() const;
    // Call on every loading timer tick, including idle ticks, to publish accumulated graphics
    // changes at most every 50 ms. The first visible geometry and completion refresh immediately.
    // Final mapping/cleanup batches share one completion refresh, rather than repainting the
    // overlapping temporary and exact presentations. Direct navigation redraws stay enabled.
    void flushProgressiveUpdates(bool force = false);
    // Call after the source document's entity nodes have been published. Final
    // objects become selectable as they are mapped; cleanup remains budgeted.
    void endProgressiveLoading();
    void cancelProgressiveLoading();
    size_t previewDisplayedCount() const;
    size_t finalMappedCount() const;
    // Counts only refreshes requested by this loading scheduler, not user navigation redraws.
    size_t progressiveRedrawCount() const;
    size_t progressiveFinalRedrawCount() const;

    // Gets/sets the ratio between physical pixels and device-independent pixels for the target window.
    // This value is dependent on the screen the window is on, and may have to be updated when the
    // target window is moved.
    // Common values are 1.0(default) on normal displays and 2.0 on Apple "retina" displays
    double devicePixelRatio() const { return m_devicePixelRatio; }
    void setDevicePixelRatio(double ratio);

    // Executes callback 'fn' on all graphics objects associated to tree node 'nodeId'
    // This also includes all children(deep node traversal)
    void foreachGraphicsObject(TreeNodeId nodeId, const std::function<void(GraphicsObjectPtr)>& fn) const;

    // Finds the tree node id associated to graphics object
    TreeNodeId nodeFromGraphicsObject(const GraphicsObjectPtr& gfxObject) const;

    // Toggles selected status of a tree node(doesn't affect Application's selection model)
    void toggleNodeSelected(TreeNodeId nodeId);

    // Sets selected status of a tree node(doesn't affect Application's selection model)
    void setNodeSelected(TreeNodeId nodeId, bool on);

    // Reconcile a subtree with the application selection, including selected
    // ancestors. Repeated calls never toggle an already selected occurrence.
    void synchronizeNodeSelection(TreeNodeId nodeId);

    // Executes action associated to a 3D sensitive item
    bool processAction(const GraphicsOwnerPtr& gfxOwner);
    // Shared click route for the real view widget and interaction regressions.
    // View-cube actions remain available before the source model is published.
    bool processViewMouseClick(Aspect_VKeyMouse button);
    void notifyUserCameraChange();

    // -- Display mode
    int activeDisplayMode(const GraphicsObjectDriverPtr& driver) const;
    void setActiveDisplayMode(const GraphicsObjectDriverPtr& driver, int mode);

    // -- Visible state of document's tree nodes
    CheckState nodeVisibleState(TreeNodeId nodeId) const;
    void setNodeVisible(TreeNodeId nodeId, bool on);

    // -- Exploding
    double explodingFactor() const { return m_explodingFactor; }
    void setExplodingFactor(double t); // Must be in [0,1]

    // -- Visibility of trihedron at world origin
    bool isOriginTrihedronVisible() const;
    void toggleOriginTrihedronVisibility();

    // -- Camera animation

    // Flags relevant to setViewCameraOrientation() function
    enum ViewOrientationFlag {
        // No flags
        ViewOrientationFlag_None = 0x0,
        // Do view "fit all" after camera orientation change
        ViewOrientationFlag_FitAll = 0x1,
        // Find closest UP vector when changing camera orientation
        ViewOrientationFlag_FindClosestUp = 0x2,
        // All flags ON
        ViewOrientationFlag_All = 0xFF
    };
    using ViewOrientationFlags = unsigned;

    V3dViewCameraAnimation* viewCameraAnimation() const { return m_cameraAnimation; }
    void setViewCameraOrientation(V3d_TypeOfOrientation projection, ViewOrientationFlags flags = 0);
    void runViewCameraAnimation(const V3dViewCameraAnimation::ViewFunction& fnViewChange);
    void stopViewCameraAnimation();

    // -- View trihedron
    enum class ViewTrihedronMode {
        None,
        V3dViewZBuffer,
        AisViewCube
    };
    ViewTrihedronMode viewTrihedronMode() const { return m_viewTrihedronMode; }
    void setViewTrihedronMode(ViewTrihedronMode mode);

    Aspect_TypeOfTriedronPosition viewTrihedronCorner() const { return m_viewTrihedronCorner; }
    void setViewTrihedronCorner(Aspect_TypeOfTriedronPosition corner);

    int aisViewCubeBoundingSize() const;
    static bool isAisViewCubeObject(const GraphicsObjectPtr& gfxObject);

    // -- Background
    struct GradientBackground {
        Quantity_Color color1;
        Quantity_Color color2;
        Aspect_GradientFillMethod fillStyle;
    };
    static const GradientBackground& defaultGradientBackground();
    static void setDefaultGradientBackground(const GradientBackground& gradientBkgnd);

    // Signals
    using MapVisibilityByTreeNodeId = std::unordered_map<TreeNodeId, CheckState>;
    mutable Signal<const MapVisibilityByTreeNodeId&> signalNodesVisibilityChanged;
    mutable Signal<const Bnd_Box&> signalGraphicsBoundingBoxChanged;
    mutable Signal<ViewTrihedronMode> signalViewTrihedronModeChanged;
    mutable Signal<Aspect_TypeOfTriedronPosition> signalViewTrihedronCornerChanged;
    mutable Signal<bool> signalOriginTrihedronVisibilityToggled;
    mutable Signal<> signalModelPublished;

    // -- Implementation
private:
    void onDocumentEntityAdded(TreeNodeId entityTreeNodeId);
    void onDocumentEntityAboutToBeDestroyed(TreeNodeId entityTreeNodeId);
    void onGraphicsSelectionChanged();

    // Maps an entity tree and its leaf nodes to graphics objects
    void mapEntity(TreeNodeId entityTreeNodeId);
    void unmapEntity(TreeNodeId entityTreeNodeId);

    struct GraphicsEntity {
        struct Object {
            explicit Object(const GraphicsObjectPtr& p) : ptr(p) {}
            GraphicsObjectPtr ptr;
            gp_Trsf trsfOriginal;
            Bnd_Box bndBox;
        };

        TreeNodeId treeNodeId;
        std::vector<Object> vecObject;
        std::unordered_map<TreeNodeId, GraphicsObjectPtr> mapTreeNodeGfxObject;
        std::unordered_map<GraphicsObjectPtr, TreeNodeId> mapGfxObjectTreeNode;
        Bnd_Box bndBox;
    };

    // Maps a leaf node to a graphics object, creating an instance when needed
    void mapLeafTreeNode(TreeNodeId leafNodeId, GraphicsObjectPtr gfxProduct, GraphicsEntity* gfxEntity);

    const GraphicsEntity* findGraphicsEntity(TreeNodeId entityTreeNodeId) const;
    GraphicsEntity* findGraphicsEntity(TreeNodeId entityTreeNodeId);

    void updateProgressiveView();
    void recomputeGraphicsBoundingBox();
    bool isNodeSelectedByApplication(TreeNodeId nodeId) const;

    void applyExplodingFactor(const GraphicsEntity& entity, double t);

    void v3dViewTrihedronDisplay(Aspect_TypeOfTriedronPosition corner);
    void configureViewCubeSizes();

    GuiApplication* m_guiApp = nullptr;
    DocumentPtr m_document;
    GraphicsScene m_gfxScene;
    OccHandle<V3d_View> m_v3dView;
    OccHandle<AIS_InteractiveObject> m_aisOriginTrihedron;
    double m_devicePixelRatio = 1.;

    V3dViewCameraAnimation* m_cameraAnimation = nullptr;
    ViewTrihedronMode m_viewTrihedronMode = ViewTrihedronMode::None;
    Aspect_TypeOfTriedronPosition m_viewTrihedronCorner = Aspect_TOTP_LEFT_UPPER;
    OccHandle<AIS_InteractiveObject> m_aisViewCube;

    std::vector<GraphicsEntity> m_vecGraphicsEntity;
    Bnd_Box m_gfxBoundingBox;

    std::unordered_map<GraphicsObjectDriverPtr, int> m_mapGfxDriverDisplayMode;
    std::unordered_map<TreeNodeId, CheckState> m_mapTreeNodeCheckState;

    double m_explodingFactor = 0.;

    ScopedSignalConnections<> m_conns;

    struct ProgressiveLoadingData;
    std::unique_ptr<ProgressiveLoadingData> m_progressive;
    bool m_sourcePublished = false;
};

} // namespace Mayo
