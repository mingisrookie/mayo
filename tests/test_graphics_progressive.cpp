/****************************************************************************
** Copyright (c) 2026, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#include "test_graphics.h"

#include "../src/base/application.h"
#include "../src/base/brep_utils.h"
#include "../src/base/document.h"
#include "../src/base/mesh_preview.h"
#include "../src/graphics/graphics_shape_object_driver.h"
#include "../src/gui/gui_application.h"
#include "../src/gui/gui_document.h"

#include <AIS_ConnectedInteractive.hxx>
#include <Aspect_Window.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRep_Builder.hxx>
#include <Graphic3d_GraphicDriver.hxx>
#include <Poly_Triangulation.hxx>

#include <QtTest/QtTest>

#include <chrono>
#include <memory>
#include <vector>

namespace Mayo {

// Same platform-specific virtual native window used by ImageWriter. Merely
// creating AIS objects without an active view does not exercise camera fitting.
OccHandle<Aspect_Window> graphicsCreateVirtualWindow(
    const OccHandle<Graphic3d_GraphicDriver>& driver, int width, int height);

namespace {

struct ProgressiveFixture {
    ApplicationPtr app = makeOccHandle<Application>();
    GuiApplication guiApp{ app };
    DocumentPtr doc;
    GuiDocument* guiDoc = nullptr;

    ProgressiveFixture()
    {
        guiApp.addGraphicsObjectDriver(makeOccHandle<GraphicsShapeObjectDriver>());
        doc = app->newDocument();
        guiDoc = guiApp.findGuiDocument(doc);
        guiDoc->setViewTrihedronMode(GuiDocument::ViewTrihedronMode::None);
        guiDoc->beginProgressiveLoading();
    }

    std::vector<GraphicsObjectPtr> displayedObjects() const
    {
        std::vector<GraphicsObjectPtr> result;
        guiDoc->graphicsScene()->foreachDisplayedObject([&](const GraphicsObjectPtr& object) {
            result.push_back(object);
        });
        return result;
    }

    void activateView()
    {
        const auto view = guiDoc->v3dView();
        view->SetWindow(graphicsCreateVirtualWindow(view->Viewer()->Driver(), 640, 480));
    }
};

std::shared_ptr<const MeshPreview> makeTrianglePreview(size_t instanceCount, double firstX = 0.)
{
    auto result = std::make_shared<MeshPreview>();
    auto triangles = makeOccHandle<Poly_Triangulation>(3, 1, false);
    triangles->SetNode(1, gp_Pnt(0, 0, 0));
    triangles->SetNode(2, gp_Pnt(10, 0, 0));
    triangles->SetNode(3, gp_Pnt(0, 10, 0));
    triangles->SetTriangle(1, Poly_Triangle(1, 2, 3));
    TopoDS_Face face;
    BRep_Builder().MakeFace(face, triangles);
    result->shape = face;
    result->triangleCount = 1;
    for (size_t i = 0; i < instanceCount; ++i) {
        gp_Trsf trsf;
        trsf.SetTranslation(gp_Vec(firstX + 20. * i, 0, 0));
        result->instances.push_back({ TopLoc_Location(trsf), {} });
    }
    return result;
}

struct AssemblyData {
    TDF_Label root;
    std::vector<TDF_Label> components;
};

AssemblyData makeAssembly(const DocumentPtr& doc, size_t count, bool lastInstanceColored = false)
{
    const auto shapeTool = doc->xcaf().shapeTool();
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(10, 20, 30);
    BRepMesh_IncrementalMesh mesh(box, 0.1);
    const TDF_Label product = shapeTool->AddShape(box, false);
    AssemblyData result;
    result.root = shapeTool->NewShape();
    for (size_t i = 0; i < count; ++i) {
        gp_Trsf trsf;
        trsf.SetTranslation(gp_Vec(50. * i, 0, 0));
        const TDF_Label component = shapeTool->AddComponent(result.root, product, TopLoc_Location(trsf));
        result.components.push_back(component);
        if (lastInstanceColored && i + 1 == count)
            doc->xcaf().colorTool()->SetColor(component, Quantity_NOC_RED, XCAFDoc_ColorGen);
    }
    shapeTool->UpdateAssemblies();
    return result;
}

void drainMappings(GuiDocument* guiDoc, size_t objectLimit = 2)
{
    for (int i = 0; i < 1000 && guiDoc->hasPendingMappings(); ++i)
        guiDoc->processPendingMappings(1000., objectLimit);
}

} // namespace

void TestGraphics::GuiDocument_progressivePreviewBudgetAndSelection_test()
{
    ProgressiveFixture fixture;
    fixture.guiDoc->addMeshPreview(makeTrianglePreview(3));
    QVERIFY(fixture.displayedObjects().empty());
    QVERIFY(fixture.guiDoc->hasPendingMappings());

    for (size_t i = 1; i <= 3; ++i) {
        QVERIFY(fixture.guiDoc->processPendingMappings(1000., 1));
        QCOMPARE(fixture.guiDoc->previewDisplayedCount(), i);
        QCOMPARE(fixture.displayedObjects().size(), i);
    }
    QVERIFY(!fixture.guiDoc->hasPendingMappings());
    QVERIFY(fixture.guiDoc->isProgressiveLoading());
    QCOMPARE(fixture.doc->entityCount(), 0);
    QCOMPARE(fixture.guiDoc->finalMappedCount(), size_t(0));
    QVERIFY(!fixture.guiDoc->graphicsBoundingBox().IsVoid());
    QVERIFY(!fixture.guiDoc->graphicsBoundingBox().IsOpen());

    for (const auto& object : fixture.displayedObjects()) {
        int activeModes = 0;
        fixture.guiDoc->graphicsScene()->foreachActiveSelectionMode(object, [&](int) { ++activeModes; });
        QCOMPARE(activeModes, 0);
        QCOMPARE(fixture.guiDoc->nodeFromGraphicsObject(object), TreeNodeId(0));
    }
}

void TestGraphics::GuiDocument_progressiveFinalMappingPreservesInstances_test()
{
    ProgressiveFixture fixture;
    fixture.guiDoc->addMeshPreview(makeTrianglePreview(1));
    fixture.guiDoc->processPendingMappings(1000., 1);

    const AssemblyData assembly = makeAssembly(fixture.doc, 3, true);
    fixture.doc->addEntityTreeNode(assembly.root);
    const TreeNodeId root = fixture.doc->firstEntityNodeId();
    QCOMPARE(fixture.guiDoc->finalMappedCount(), size_t(0));
    fixture.guiDoc->endProgressiveLoading();
    fixture.guiDoc->processPendingMappings(1000., 1);
    QCOMPARE(fixture.guiDoc->finalMappedCount(), size_t(1));
    QVERIFY(fixture.guiDoc->hasPendingMappings());
    // The first exact object must not remove the rest of the preview prematurely.
    QCOMPARE(fixture.displayedObjects().size(), size_t(2));
    drainMappings(fixture.guiDoc);

    QVERIFY(!fixture.guiDoc->hasPendingMappings());
    QVERIFY(!fixture.guiDoc->isProgressiveLoading());
    QCOMPARE(fixture.guiDoc->finalMappedCount(), size_t(3));
    QCOMPARE(fixture.displayedObjects().size(), size_t(3));
    std::vector<GraphicsObjectPtr> objects;
    fixture.guiDoc->foreachGraphicsObject(root, [&](GraphicsObjectPtr object) { objects.push_back(object); });
    QCOMPARE(objects.size(), size_t(3));

    const auto first = OccHandle<AIS_ConnectedInteractive>::DownCast(objects[0]);
    const auto second = OccHandle<AIS_ConnectedInteractive>::DownCast(objects[1]);
    QVERIFY(first && second);
    QCOMPARE(first->ConnectedTo(), second->ConnectedTo());
    QVERIFY(OccHandle<AIS_ConnectedInteractive>::DownCast(objects[2]).IsNull());
    for (size_t i = 0; i < objects.size(); ++i) {
        const TreeNodeId node = fixture.guiDoc->nodeFromGraphicsObject(objects[i]);
        QCOMPARE(fixture.doc->modelTree().nodeData(node), assembly.components[i]);
        int activeModes = 0;
        fixture.guiDoc->graphicsScene()->foreachActiveSelectionMode(objects[i], [&](int) { ++activeModes; });
        QVERIFY(activeModes > 0);
    }
}

void TestGraphics::GuiDocument_progressivePendingVisibility_test()
{
    ProgressiveFixture fixture;
    const AssemblyData assembly = makeAssembly(fixture.doc, 2);
    fixture.doc->addEntityTreeNode(assembly.root);
    const TreeNodeId root = fixture.doc->firstEntityNodeId();
    const TreeNodeId firstComponent = fixture.doc->modelTree().nodeChildFirst(root);
    const TreeNodeId secondComponent = fixture.doc->modelTree().nodeSiblingNext(firstComponent);
    QVERIFY(firstComponent != 0 && secondComponent != 0);
    fixture.guiDoc->setNodeVisible(secondComponent, false);
    QCOMPARE(fixture.guiDoc->nodeVisibleState(root), CheckState::Partially);
    fixture.guiDoc->endProgressiveLoading();
    drainMappings(fixture.guiDoc, 1);

    bool foundHidden = false;
    fixture.guiDoc->foreachGraphicsObject(secondComponent, [&](GraphicsObjectPtr object) {
        foundHidden = true;
        QVERIFY(!fixture.guiDoc->graphicsScene()->isObjectVisible(object));
    });
    QVERIFY(foundHidden);
    QCOMPARE(fixture.guiDoc->nodeVisibleState(secondComponent), CheckState::Off);
    QCOMPARE(fixture.guiDoc->nodeVisibleState(firstComponent), CheckState::On);
    QCOMPARE(fixture.guiDoc->finalMappedCount(), size_t(2));
}

void TestGraphics::GuiDocument_progressiveCancelAndRestart_test()
{
    ProgressiveFixture fixture;
    fixture.guiDoc->addMeshPreview(makeTrianglePreview(3));
    fixture.guiDoc->processPendingMappings(1000., 1);
    QCOMPARE(fixture.displayedObjects().size(), size_t(1));
    fixture.guiDoc->cancelProgressiveLoading();
    QVERIFY(!fixture.guiDoc->isProgressiveLoading());
    QVERIFY(!fixture.guiDoc->hasPendingMappings());
    QVERIFY(fixture.displayedObjects().empty());
    QVERIFY(fixture.guiDoc->graphicsBoundingBox().IsVoid());

    fixture.guiDoc->beginProgressiveLoading();
    QCOMPARE(fixture.guiDoc->previewDisplayedCount(), size_t(0));
    QCOMPARE(fixture.guiDoc->finalMappedCount(), size_t(0));
    fixture.guiDoc->addMeshPreview(makeTrianglePreview(2));
    fixture.guiDoc->endProgressiveLoading();
    drainMappings(fixture.guiDoc);
    QVERIFY(!fixture.guiDoc->isProgressiveLoading());
    QVERIFY(fixture.displayedObjects().empty());
    QCOMPARE(fixture.guiDoc->previewDisplayedCount(), size_t(0));
    // A completion without any packets also must leave the document unlocked.
    fixture.guiDoc->beginProgressiveLoading();
    fixture.guiDoc->endProgressiveLoading();
    QVERIFY(!fixture.guiDoc->isProgressiveLoading());
}

void TestGraphics::GuiDocument_progressiveCameraFitOnce_test()
{
    ProgressiveFixture fixture;
    fixture.activateView();
    QVERIFY(fixture.guiDoc->v3dView()->View()->IsActive());
    Bnd_Box wholeModel;
    wholeModel.Add(gp_Pnt(0, 0, 0));
    wholeModel.Add(gp_Pnt(1000, 1000, 1000));
    fixture.guiDoc->setProgressiveViewBounds(wholeModel);
    fixture.guiDoc->addMeshPreview(makeTrianglePreview(1));
    fixture.guiDoc->processPendingMappings(1000., 1);
    QVERIFY(fixture.guiDoc->v3dView()->View()->NumberOfDisplayedStructures() > 0);
    const auto camera = fixture.guiDoc->v3dView()->Camera();
    QVERIFY(camera->Scale() > 100.);
    const double userScale = camera->Scale() * 0.6;
    camera->SetScale(userScale);
    fixture.guiDoc->setProgressiveViewBounds(wholeModel, true);
    fixture.guiDoc->addMeshPreview(makeTrianglePreview(1, 500.));
    fixture.guiDoc->processPendingMappings(1000., 1);
    QCOMPARE(camera->Scale(), userScale);
    fixture.guiDoc->endProgressiveLoading();
    drainMappings(fixture.guiDoc, 1);
    QCOMPARE(camera->Scale(), userScale);
}

void TestGraphics::GuiDocument_progressiveFinalBounds_test()
{
    ProgressiveFixture fixture;
    fixture.activateView();
    QVERIFY(fixture.guiDoc->v3dView()->View()->IsActive());
    // The real controller supplies known bounds with each detached snapshot.
    // A synthetic AIS object without a native window need not have a computed
    // presentation bounding box before its first paint.
    Bnd_Box partialBounds;
    partialBounds.Add(gp_Pnt(0, 0, 0));
    partialBounds.Add(gp_Pnt(10, 10, 0));
    fixture.guiDoc->setProgressiveViewBounds(partialBounds);
    fixture.guiDoc->addMeshPreview(makeTrianglePreview(1));
    fixture.guiDoc->processPendingMappings(1000., 1);
    QVERIFY(fixture.guiDoc->v3dView()->View()->NumberOfDisplayedStructures() > 0);
    const auto camera = fixture.guiDoc->v3dView()->Camera();
    const double partialScale = camera->Scale();
    QVERIFY(partialScale < 100.);
    Bnd_Box completeBounds;
    completeBounds.Add(gp_Pnt(0, 0, 0));
    completeBounds.Add(gp_Pnt(1000, 1000, 1000));
    fixture.guiDoc->setProgressiveViewBounds(completeBounds, true);
    fixture.guiDoc->flushProgressiveUpdates(true);
    QVERIFY(camera->Scale() > partialScale * 10.);
}

void TestGraphics::GuiDocument_progressiveRefreshCoalescing_test()
{
    ProgressiveFixture fixture;
    int redrawRequests = 0;
    int boundsNotifications = 0;
    ScopedSignalConnections<2> connections;
    connections.add(fixture.guiDoc->graphicsScene()->signalRedrawRequested.connectSlot(
        [&] { ++redrawRequests; }));
    connections.add(fixture.guiDoc->signalGraphicsBoundingBoxChanged.connectSlot(
        [&] { ++boundsNotifications; }));
    fixture.guiDoc->addMeshPreview(makeTrianglePreview(16));

    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    for (size_t i = 0; i < 16; ++i) {
        QVERIFY(fixture.guiDoc->processPendingMappings(1000., 1));
        if (i == 0)
            QCOMPARE(redrawRequests, 1); // The first partial model is immediately visible.
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
    // Use elapsed time rather than assuming a particular CPU speed. Additional tiny mapping
    // batches must not force one paint each, even when the controller pumps them rapidly.
    QVERIFY(redrawRequests <= 1 + elapsed.count() / 50);
    QCOMPARE(boundsNotifications, redrawRequests);

    fixture.guiDoc->flushProgressiveUpdates(true);
    const int flushedRequests = redrawRequests;
    fixture.guiDoc->flushProgressiveUpdates(true);
    QCOMPARE(redrawRequests, flushedRequests); // No duplicate notification without changes.
    fixture.guiDoc->endProgressiveLoading();
    drainMappings(fixture.guiDoc, 1);
    QVERIFY(!fixture.guiDoc->isProgressiveLoading());
    QVERIFY(redrawRequests > flushedRequests); // Completion cannot leave the final frame stale.
    QCOMPARE(boundsNotifications, redrawRequests);
}

void TestGraphics::GuiDocument_progressiveFinalRefreshCoalescing_test()
{
    ProgressiveFixture fixture;
    int redrawRequests = 0;
    ScopedSignalConnections<1> connections;
    connections.add(fixture.guiDoc->graphicsScene()->signalRedrawRequested.connectSlot(
        [&] { ++redrawRequests; }));
    fixture.guiDoc->addMeshPreview(makeTrianglePreview(3));
    fixture.guiDoc->processPendingMappings(1000., 3);
    fixture.guiDoc->flushProgressiveUpdates(true);
    QCOMPARE(fixture.guiDoc->previewDisplayedCount(), size_t(3));
    const int previewRedraws = redrawRequests;
    QVERIFY(previewRedraws > 0);
    QCOMPARE(fixture.guiDoc->progressiveRedrawCount(), size_t(previewRedraws));

    const AssemblyData assembly = makeAssembly(fixture.doc, 3);
    fixture.doc->addEntityTreeNode(assembly.root);
    fixture.guiDoc->endProgressiveLoading();
    fixture.guiDoc->processPendingMappings(1000., 1);
    QCOMPARE(fixture.guiDoc->finalMappedCount(), size_t(1));
    QCOMPARE(fixture.displayedObjects().size(), size_t(4));
    fixture.guiDoc->flushProgressiveUpdates(true);
    QCOMPARE(redrawRequests, previewRedraws);
    QCOMPARE(fixture.guiDoc->progressiveFinalRedrawCount(), size_t(0));

    // Camera interaction uses the scene directly and must not be blocked by the scheduler.
    const auto camera = fixture.guiDoc->v3dView()->Camera();
    const double userScale = camera->Scale() * 0.6;
    camera->SetScale(userScale);
    fixture.guiDoc->graphicsScene()->redraw();
    QCOMPARE(redrawRequests, previewRedraws + 1);
    QCOMPARE(fixture.guiDoc->progressiveRedrawCount(), size_t(previewRedraws));

    // Use an object budget to cross the exact mapping, preview removal and selection phases.
    for (int i = 0; i < 100 && fixture.guiDoc->hasPendingMappings(); ++i) {
        fixture.guiDoc->processPendingMappings(1000., 1);
        fixture.guiDoc->flushProgressiveUpdates(true);
        if (fixture.guiDoc->hasPendingMappings())
            QCOMPARE(redrawRequests, previewRedraws + 1);
    }
    QVERIFY(!fixture.guiDoc->isProgressiveLoading());
    QCOMPARE(fixture.guiDoc->finalMappedCount(), size_t(3));
    QCOMPARE(fixture.displayedObjects().size(), size_t(3));
    QCOMPARE(redrawRequests, previewRedraws + 2);
    QCOMPARE(fixture.guiDoc->progressiveRedrawCount(), size_t(previewRedraws + 1));
    QCOMPARE(fixture.guiDoc->progressiveFinalRedrawCount(), size_t(1));
    QCOMPARE(camera->Scale(), userScale);
    for (const auto& object : fixture.displayedObjects()) {
        int activeModes = 0;
        fixture.guiDoc->graphicsScene()->foreachActiveSelectionMode(object, [&](int) { ++activeModes; });
        QVERIFY(activeModes > 0);
    }
}

} // namespace Mayo
