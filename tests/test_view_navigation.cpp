/****************************************************************************
** Copyright (c) 2026, Mayo contributors
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#include "test_view_navigation.h"

#include "../src/app/theme.h"
#include "../src/app/widget_occ_view.h"
#include "../src/app/widget_occ_view_controller.h"
#include "../src/base/application.h"
#include "../src/base/application_item_selection_model.h"
#include "../src/base/brep_utils.h"
#include "../src/base/document.h"
#include "../src/base/mesh_preview.h"
#include "../src/base/quantity.h"
#include "../src/graphics/graphics_shape_object_driver.h"
#include "../src/graphics/opengl_utils.h"
#include "../src/gui/gui_application.h"
#include "../src/gui/gui_document.h"
#include "../src/qtbackend/qt_animation_backend.h"

#include <AIS_Shape.hxx>
#include <AIS_ViewCube.hxx>
#include <AIS_DisplayMode.hxx>
#include <Aspect_Window.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRep_Builder.hxx>
#include <Image_AlienPixMap.hxx>
#include <OpenGl_FrameStats.hxx>
#include <Poly_Triangulation.hxx>
#include <TCollection_AsciiString.hxx>

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtGui/QKeyEvent>
#include <QtGui/QMouseEvent>
#include <QtGui/QWheelEvent>
#include <QtTest/QtTest>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <memory>

namespace Mayo {

// Same real theme implementation as the application; only its process-owned
// bootstrap lives here because this test has its own QApplication entry point.
Theme* mayoTheme()
{
    static std::unique_ptr<Theme> theme(createTheme(QStringLiteral("classic")));
    return theme.get();
}

OccHandle<Aspect_Window> graphicsCreateVirtualWindow(
        const OccHandle<Graphic3d_GraphicDriver>& driver, int width, int height);

namespace {

// A real QWidget input surface attached to a real native OCCT virtual view.
// The test sends Qt mouse events through the production controller; it never
// fabricates a ViewCubeOwner or calls the cube action directly.
class InputView : public QWidget, public IWidgetOccView {
public:
    explicit InputView(const OccHandle<V3d_View>& view)
        : IWidgetOccView(view)
    {
        this->resize(640, 480);
        this->setMouseTracking(true);
        view->SetWindow(graphicsCreateVirtualWindow(view->Viewer()->Driver(), width(), height()));
        view->MustBeResized();
    }

    QWidget* widget() override { return this; }
    bool supportsWidgetOpacity() const override { return false; }
    void redraw() override
    {
        ++redrawRequests;
        if (deferredRedraw) {
            this->update();
            return;
        }
        this->renderFrame();
    }

    int renderedFrames = 0;
    int redrawRequests = 0;
    bool deferredRedraw = false;

protected:
    void paintEvent(QPaintEvent*) override
    {
        if (deferredRedraw)
            this->renderFrame();
    }

private:
    void renderFrame()
    {
        this->renderView();
        ++renderedFrames;
        this->signalFrameRendered.send();
    }
};

#if OCC_VERSION_HEX >= 0x070600
// Count actual OCCT renderer entry, including V3d_View::Update() calls which
// bypass IWidgetOccView and would be invisible to an application-only counter.
class FrameCounter : public OpenGl_FrameStats {
public:
    void FrameStart(const OccHandle<Graphic3d_CView>& view, bool immediateOnly) override
    {
        if (!immediateOnly)
            ++fullRedraws;
        OpenGl_FrameStats::FrameStart(view, immediateOnly);
    }

    int fullRedraws = 0;
};
#endif

#if OCC_VERSION_HEX >= 0x070800
class HlrShape : public AIS_Shape {
public:
    using AIS_Shape::AIS_Shape;
    int computations = 0;
    gp_Dir lastDirection;

protected:
    void computeHLR(const OccHandle<Graphic3d_Camera>& camera,
                    const OccHandle<TopLoc_Datum3D>& transform,
                    const OccHandle<Prs3d_Presentation>& presentation) override
    {
        ++computations;
        lastDirection = camera->Direction();
        AIS_Shape::computeHLR(camera, transform, presentation);
    }
};
#endif

std::shared_ptr<const MeshPreview> makePreview()
{
    auto preview = std::make_shared<MeshPreview>();
    auto triangles = makeOccHandle<Poly_Triangulation>(4, 4, false);
    triangles->SetNode(1, gp_Pnt(0, 0, 0));
    triangles->SetNode(2, gp_Pnt(10, 0, 0));
    triangles->SetNode(3, gp_Pnt(0, 15, 0));
    triangles->SetNode(4, gp_Pnt(0, 0, 20));
    triangles->SetTriangle(1, Poly_Triangle(1, 3, 2));
    triangles->SetTriangle(2, Poly_Triangle(1, 2, 4));
    triangles->SetTriangle(3, Poly_Triangle(1, 4, 3));
    triangles->SetTriangle(4, Poly_Triangle(2, 3, 4));
    preview->shape = BRepUtils::makeFace(triangles);
    preview->instances.push_back({{}, {}});
    preview->triangleCount = 4;
    preview->rootBounds.Add(gp_Pnt(0, 0, 0));
    preview->rootBounds.Add(gp_Pnt(10, 15, 20));
    return preview;
}

struct NavigationFixture {
    ApplicationPtr app = makeOccHandle<Application>();
    GuiApplication guiApp{app};
    DocumentPtr document;
    GuiDocument* guiDocument = nullptr;
    std::unique_ptr<InputView> inputView;
    std::unique_ptr<WidgetOccViewController> controller;
    ScopedSignalConnections<5> connections;
    int mouseMoves = 0;
    int mouseClicks = 0;
    bool lastClickHandled = false;

    explicit NavigationFixture(bool showPreview = true)
    {
        guiApp.addGraphicsObjectDriver(makeOccHandle<GraphicsShapeObjectDriver>());
        document = app->newDocument();
        guiDocument = guiApp.findGuiDocument(document);
        inputView = std::make_unique<InputView>(guiDocument->v3dView());
        controller = std::make_unique<WidgetOccViewController>(inputView.get());
        guiDocument->setViewTrihedronCorner(Aspect_TOTP_LEFT_LOWER);
        guiDocument->v3dView()->SetProj(V3d_XposYnegZpos);
        guiDocument->beginProgressiveLoading();
        document->setLoading(true);
        auto scene = guiDocument->graphicsScene();
        scene->setSelectionMode(GraphicsScene::SelectionMode::None);
        connections.add(controller->signalMouseMoved.connectSlot([this, scene](int x, int y) {
            ++mouseMoves;
            scene->highlightAt(x, y, guiDocument->v3dView());
            inputView->redraw();
        }));
        connections.add(controller->signalMouseButtonClicked.connectSlot([this](Aspect_VKeyMouse button) {
            ++mouseClicks;
            // Same production dispatch used by WidgetGuiDocument. It must allow
            // camera actions while refusing unpublished model selection.
            lastClickHandled = guiDocument->processViewMouseClick(button);
            if (lastClickHandled)
                inputView->redraw();
        }));
        const auto userCameraChange = [this] {
            guiDocument->notifyUserCameraChange();
            guiDocument->stopViewCameraAnimation();
        };
        connections.add(controller->signalDynamicActionStarted.connectSlot(userCameraChange));
        connections.add(controller->signalViewScaled.connectSlot(userCameraChange));
        connections.add(scene->signalRedrawRequested.connectSlot([this] { inputView->redraw(); }));
        guiDocument->viewCameraAnimation()->setBackend(std::make_unique<QtAnimationBackend>());
        guiDocument->viewCameraAnimation()->setDuration(80 * Quantity_Millisecond);
        guiDocument->viewCameraAnimation()->setRenderFunction([this](const auto&) { inputView->redraw(); });
        if (showPreview) {
            const auto preview = makePreview();
            guiDocument->setProgressiveViewBounds(preview->rootBounds);
            guiDocument->addMeshPreview(preview);
            guiDocument->processPendingMappings(1000., 4);
        }
        inputView->redraw();
    }

    ~NavigationFixture()
    {
        guiDocument->stopViewCameraAnimation();
        document->setLoading(false);
        app->closeDocument(document);
    }

    void sendMouse(QEvent::Type type, const QPoint& position,
                   Qt::MouseButton button = Qt::NoButton, Qt::MouseButtons buttons = Qt::NoButton)
    {
        QMouseEvent event(type, QPointF(position), QPointF(inputView->mapToGlobal(position)),
                          button, buttons, Qt::NoModifier);
        QCoreApplication::sendEvent(inputView.get(), &event);
    }

    void click(const QPoint& position)
    {
        this->sendMouse(QEvent::MouseMove, position);
        this->sendMouse(QEvent::MouseButtonPress, position, Qt::LeftButton, Qt::LeftButton);
        this->sendMouse(QEvent::MouseButtonRelease, position, Qt::LeftButton);
    }
};

QPoint findDetectedPosition(NavigationFixture& fixture,
                           const std::function<bool(const GraphicsOwnerPtr&)>& matches,
                           bool cubeOnly)
{
    const auto view = fixture.guiDocument->v3dView();
    const int width = fixture.inputView->width();
    const int height = fixture.inputView->height();
    // Derive the cube search region from its actual configured size/corner.
    // The final point is accepted only when OCCT detects the requested owner.
    const int extent = fixture.guiDocument->aisViewCubeBoundingSize() + 32;
    const int xEnd = cubeOnly ? std::min(width, extent) : width;
    const int yStart = cubeOnly ? std::max(0, height - extent) : 0;
    for (int y = yStart + 2; y < height; y += 4) {
        for (int x = 2; x < xEnd; x += 4) {
            fixture.guiDocument->graphicsScene()->highlightAt(x, y, view);
            if (matches(fixture.guiDocument->graphicsScene()->currentHighlightedOwner()))
                return {x, y};
        }
    }
    return {-1, -1};
}

bool sameCamera(const OccHandle<Graphic3d_Camera>& first, const OccHandle<Graphic3d_Camera>& second)
{
    return first->ProjectionType() == second->ProjectionType()
            && first->Eye().IsEqual(second->Eye(), 1.e-6)
            && first->Center().IsEqual(second->Center(), 1.e-6)
            && first->Up().IsEqual(second->Up(), 1.e-9)
            && std::abs(first->Scale() - second->Scale()) < 1.e-6;
}

Bnd_Box largeFinalBounds()
{
    Bnd_Box bounds;
    bounds.Add(gp_Pnt(-500, -800, -300));
    bounds.Add(gp_Pnt(1000, 1000, 1000));
    return bounds;
}

void publishFinalModel(NavigationFixture& fixture)
{
    const TopoDS_Shape shape = BRepPrimAPI_MakeBox(10, 15, 20);
    BRepMesh_IncrementalMesh mesh(shape, .1);
    const TDF_Label label = fixture.document->newEntityShapeLabel();
    fixture.document->xcaf().setShape(label, shape);
    fixture.document->addEntityTreeNode(label);
    fixture.guiDocument->endProgressiveLoading();
    for (int i = 0; i < 1000 && fixture.guiDocument->hasPendingMappings(); ++i)
        fixture.guiDocument->processPendingMappings(1000., 1);
}

} // namespace

void TestViewNavigation::loadingViewCubeClick_test_data()
{
    QTest::addColumn<int>("orientation");
    QTest::addColumn<bool>("initialPreview");
    QTest::newRow("TOP with preview") << int(V3d_Zpos) << true;
    QTest::newRow("FRONT with preview") << int(V3d_Yneg) << true;
    QTest::newRow("TOP before first geometry") << int(V3d_Zpos) << false;
    QTest::newRow("FRONT before first geometry") << int(V3d_Yneg) << false;
}

void TestViewNavigation::loadingViewCubeClick_test()
{
    QFETCH(int, orientation);
    QFETCH(bool, initialPreview);
    NavigationFixture fixture(initialPreview);
    QVERIFY(fixture.guiDocument->v3dView()->View()->IsActive());
    QVERIFY(fixture.document->isLoading());
    QVERIFY(!fixture.guiDocument->isModelPublished());
    QVERIFY(fixture.guiDocument->graphicsScene()->selectionMode() == GraphicsScene::SelectionMode::None);
    const auto wanted = V3d_TypeOfOrientation(orientation);
    const QPoint point = findDetectedPosition(fixture, [=](const GraphicsOwnerPtr& owner) {
        const auto cube = OccHandle<AIS_ViewCubeOwner>::DownCast(owner);
        return cube && cube->MainOrientation() == wanted;
    }, true);
    QVERIFY2(point.x() >= 0, "The active native view did not expose the requested actual cube face");

    const int framesBefore = fixture.inputView->renderedFrames;
    fixture.click(point);
    QCOMPARE(fixture.mouseMoves, 1);
    QCOMPARE(fixture.mouseClicks, 1);
    QVERIFY(fixture.lastClickHandled);
    const auto detected = OccHandle<AIS_ViewCubeOwner>::DownCast(
            fixture.guiDocument->graphicsScene()->currentHighlightedOwner());
    QVERIFY(detected);
    QCOMPARE(int(detected->MainOrientation()), orientation);
    QCOMPARE(fixture.guiDocument->graphicsScene()->selectedCount(), 0);
    QVERIFY(fixture.guiApp.selectionModel()->selectedItems().empty());
    auto expected = makeOccHandle<Graphic3d_Camera>();
    if (initialPreview) {
        QVERIFY(fixture.guiDocument->viewCameraAnimation()->isRunning());
        expected->Copy(fixture.guiDocument->viewCameraAnimation()->cameraEnd());
        auto beforeFinalBounds = makeOccHandle<Graphic3d_Camera>();
        beforeFinalBounds->Copy(fixture.guiDocument->v3dView()->Camera());

        // At animation start the camera still equals the old automatic fit. An
        // equality-only heuristic must not mistake the requested cube action
        // for no user navigation and apply a competing automatic fit.
        fixture.guiDocument->setProgressiveViewBounds(largeFinalBounds(), true);
        fixture.guiDocument->flushProgressiveUpdates(true);
        QVERIFY(sameCamera(fixture.guiDocument->v3dView()->Camera(), beforeFinalBounds));
        QTRY_VERIFY_WITH_TIMEOUT(!fixture.guiDocument->viewCameraAnimation()->isRunning(), 3000);
        QVERIFY(sameCamera(fixture.guiDocument->v3dView()->Camera(), expected));
    }
    else {
        // An orientation chosen while the view is empty still needs one initial
        // framing operation when geometry arrives. Otherwise a tiny/distant
        // first product could remain effectively invisible at the default zoom.
        QVERIFY(!fixture.guiDocument->viewCameraAnimation()->isRunning());
        const double emptyScale = fixture.guiDocument->v3dView()->Camera()->Scale();
        const auto preview = makePreview();
        fixture.guiDocument->setProgressiveViewBounds(preview->rootBounds);
        fixture.guiDocument->addMeshPreview(preview);
        fixture.guiDocument->processPendingMappings(1000., 4);
        fixture.guiDocument->flushProgressiveUpdates(true);
        QVERIFY(fixture.guiDocument->v3dView()->Camera()->Scale() < emptyScale * .5);
        expected->Copy(fixture.guiDocument->v3dView()->Camera());
        fixture.guiDocument->setProgressiveViewBounds(largeFinalBounds(), true);
        fixture.guiDocument->flushProgressiveUpdates(true);
        QVERIFY(sameCamera(fixture.guiDocument->v3dView()->Camera(), expected));
    }
    QVERIFY(fixture.inputView->renderedFrames > framesBefore);
    const gp_Dir expectedDirection = wanted == V3d_Zpos ? gp_Dir(0, 0, -1) : gp_Dir(0, 1, 0);
    QVERIFY(fixture.guiDocument->v3dView()->Camera()->Direction().IsEqual(expectedDirection, 1.e-9));

    QDir().mkpath(QStringLiteral("tests/outputs/view-navigation"));
    const std::string imagePath = std::string("tests/outputs/view-navigation/loading-")
            + (wanted == V3d_Zpos ? "top" : "front") + (initialPreview ? "" : "-before-geometry") + ".png";
    Image_AlienPixMap image;
    QVERIFY(fixture.guiDocument->v3dView()->ToPixMap(image, 640, 480));
    QVERIFY(image.Save(TCollection_AsciiString(imagePath.c_str())));
    publishFinalModel(fixture);
    QVERIFY(fixture.guiDocument->isModelPublished());
    QVERIFY(!fixture.guiDocument->isProgressiveLoading());
    QCOMPARE(fixture.guiDocument->finalMappedCount(), size_t(1));
    QVERIFY(fixture.document->isLoading()); // Navigation never unlocks measuring/export.
    QVERIFY(sameCamera(fixture.guiDocument->v3dView()->Camera(), expected));
}

void TestViewNavigation::loadingModelClickIsBlocked_test()
{
    NavigationFixture fixture;
    const TopoDS_Shape shape = BRepPrimAPI_MakeBox(10, 15, 20);
    BRepMesh_IncrementalMesh mesh(shape, .1);
    const auto object = makeOccHandle<AIS_Shape>(shape);
    object->SetDisplayMode(AIS_Shaded);
    auto scene = fixture.guiDocument->graphicsScene();
    scene->addObject(object);
    // The source-publication guard must protect model clicks itself, even if
    // another UI tool has temporarily changed the scene's selection mode.
    scene->setSelectionMode(GraphicsScene::SelectionMode::Single);
    fixture.inputView->redraw();
    const QPoint point = findDetectedPosition(fixture, [&](const GraphicsOwnerPtr& owner) {
        return owner && owner->Selectable() == object;
    }, false);
    QVERIFY(point.x() >= 0);
    fixture.click(point);
    QCOMPARE(fixture.mouseClicks, 1);
    QVERIFY(!fixture.lastClickHandled);
    QCOMPARE(scene->selectedCount(), 0);
    QVERIFY(fixture.guiApp.selectionModel()->selectedItems().empty());
    QVERIFY(fixture.document->isLoading());
    QVERIFY(!fixture.guiDocument->isModelPublished());
    scene->eraseObject(object);
}

void TestViewNavigation::loadingWheelNavigationPreservesCamera_test()
{
    NavigationFixture fixture;
    const double scaleBefore = fixture.guiDocument->v3dView()->Camera()->Scale();
    const QPoint point(320, 240);
    QWheelEvent wheel(QPointF(point), QPointF(fixture.inputView->mapToGlobal(point)),
                      QPoint(), QPoint(0, 120), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
    QCoreApplication::sendEvent(fixture.inputView.get(), &wheel);
    const auto camera = fixture.guiDocument->v3dView()->Camera();
    QVERIFY(std::abs(camera->Scale() - scaleBefore) > 1.e-6);
    auto expected = makeOccHandle<Graphic3d_Camera>();
    expected->Copy(camera);
    fixture.guiDocument->setProgressiveViewBounds(largeFinalBounds(), true);
    fixture.guiDocument->flushProgressiveUpdates(true);
    QVERIFY(sameCamera(camera, expected));
    publishFinalModel(fixture);
    QVERIFY(sameCamera(camera, expected));
    QVERIFY(fixture.document->isLoading());
}

void TestViewNavigation::navigationDrawsOnce_test_data()
{
    QTest::addColumn<QString>("action");
    QTest::addColumn<bool>("deferred");
    QTest::addColumn<bool>("immediate");
    for (const char* action : { "rotate", "pan", "zoom" }) {
        for (bool deferred : { false, true }) {
            for (bool immediate : { false, true }) {
                const QByteArray name = QByteArray(action) + (deferred ? " deferred" : " native")
                        + (immediate ? " default update" : " update already disabled");
                QTest::newRow(name) << QString::fromLatin1(action) << deferred << immediate;
            }
        }
    }
}

void TestViewNavigation::navigationDrawsOnce_test()
{
#if OCC_VERSION_HEX >= 0x070600
    QFETCH(QString, action);
    QFETCH(bool, deferred);
    QFETCH(bool, immediate);
    NavigationFixture fixture;
    publishFinalModel(fixture);
    fixture.document->setLoading(false);
    fixture.controller->setNavigationStyle(View3dNavigationStyle::Mayo);
    auto view = fixture.guiDocument->v3dView();
    auto scene = fixture.guiDocument->graphicsScene();
    scene->setSelectionMode(GraphicsScene::SelectionMode::Single);
    const QPoint selectedPoint = findDetectedPosition(fixture, [](const GraphicsOwnerPtr& owner) {
        return owner && !OccHandle<AIS_ViewCubeOwner>::DownCast(owner);
    }, false);
    QVERIFY(selectedPoint.x() >= 0);
    scene->setOwnerSelected(scene->currentHighlightedOwner(), true);
    QCOMPARE(scene->selectedCount(), 1);
    const auto selectedOwner = scene->firstSelectedOwner();
    const int msaa = view->RenderingParams().NbMsaaSamples;
    const auto resolutionScale = view->RenderingParams().RenderResolutionScale;
    const bool computedMode = view->ComputedMode();

    fixture.inputView->deferredRedraw = deferred;
    if (deferred) {
        const int before = fixture.inputView->renderedFrames;
        fixture.inputView->show();
        QTRY_VERIFY(fixture.inputView->renderedFrames > before);
        QCoreApplication::processEvents();
    }
    auto initialCamera = makeOccHandle<Graphic3d_Camera>();
    initialCamera->Copy(view->Camera());
    auto counter = makeOccHandle<FrameCounter>();
    OpenGlUtils::glContext(view)->SetFrameStats(counter);
    view->SetImmediateUpdate(immediate);
    const int requestsBefore = fixture.inputView->redrawRequests;
    const int framesBefore = fixture.inputView->renderedFrames;

    const QPoint initialPosition(250, 190);
    const auto position = [&](int i) { return initialPosition + QPoint(3 * i, 2 * i); };
    Qt::MouseButtons buttons = action == "pan" ? Qt::RightButton : Qt::LeftButton;
    fixture.sendMouse(QEvent::MouseButtonPress, initialPosition,
                      action == "pan" ? Qt::RightButton : Qt::LeftButton, buttons);
    if (action == "zoom") {
        buttons |= Qt::RightButton;
        fixture.sendMouse(QEvent::MouseButtonPress, initialPosition, Qt::RightButton, buttons);
    }
    constexpr int moves = 8;
    for (int i = 1; i <= moves; ++i)
        fixture.sendMouse(QEvent::MouseMove, position(i), Qt::NoButton, buttons);

    // A burst may update the camera many times before Qt paints. None of those
    // input handlers may render behind the widget's back. The fallback/native
    // widget still performs exactly one real redraw per requested update.
    const int requested = action == "pan" ? moves : moves - 1;
    QCOMPARE(fixture.inputView->redrawRequests - requestsBefore, requested);
    QCOMPARE(counter->fullRedraws, deferred ? 0 : requested);
    if (deferred) {
        QTRY_VERIFY(fixture.inputView->renderedFrames > framesBefore);
        QCOMPARE(counter->fullRedraws, 1);
    }
    QCOMPARE(view->SetImmediateUpdate(immediate), immediate);
    QCOMPARE(view->RenderingParams().NbMsaaSamples, msaa);
    QCOMPARE(view->RenderingParams().RenderResolutionScale, resolutionScale);
    QCOMPARE(view->ComputedMode(), computedMode);
    QCOMPARE(scene->selectedCount(), 1);
    QVERIFY(scene->firstSelectedOwner() == selectedOwner);
    auto actualCamera = makeOccHandle<Graphic3d_Camera>();
    actualCamera->Copy(view->Camera());
    QVERIFY(!sameCamera(initialCamera, actualCamera));

    // Compare the final pose with the same OCCT operations applied directly.
    // Rendering coalescence must not discard pan deltas or rotation/zoom input.
    view->Camera()->Copy(initialCamera);
    view->SetImmediateUpdate(false);
    for (int i = 1; i <= moves; ++i) {
        if (action == "rotate") {
            if (i == 1)
                view->StartRotation(position(i).x(), position(i).y());
            else
                view->Rotation(position(i).x(), position(i).y());
        }
        else if (action == "pan") {
            view->Pan(3, -2);
        }
        else if (i == 1) {
            view->StartZoomAtPoint(position(i).x(), position(i).y());
        }
        else {
            view->Zoom(-position(i - 1).y(), 0, -position(i).y(), 0);
        }
    }
    view->Redraw();
    QVERIFY(sameCamera(view->Camera(), actualCamera));
    view->SetImmediateUpdate(immediate);
#else
    QSKIP("Actual frame-entry statistics require OCCT 7.6 or newer");
#endif
}

void TestViewNavigation::navigationExplicitRedraws_test()
{
#if OCC_VERSION_HEX >= 0x070600
    NavigationFixture fixture;
    fixture.controller->setNavigationStyle(View3dNavigationStyle::Mayo);
    auto view = fixture.guiDocument->v3dView();
    auto counter = makeOccHandle<FrameCounter>();
    OpenGlUtils::glContext(view)->SetFrameStats(counter);

    // Reproduce the old two-render path using the actual OCCT library. Merely
    // counting widget requests would miss the first render inside Pan().
    view->SetImmediateUpdate(true);
    view->Pan(1, 1);
    QCOMPARE(counter->fullRedraws, 1);
    fixture.inputView->redraw();
    QCOMPARE(counter->fullRedraws, 2);

    counter->fullRedraws = 0;
    fixture.controller->zoomIn();
    QCOMPARE(counter->fullRedraws, 1);
    fixture.controller->zoomOut();
    QCOMPARE(counter->fullRedraws, 2);
    fixture.controller->turn(V3d_Z, 15 * Quantity_Degree);
    QCOMPARE(counter->fullRedraws, 3);
    QCOMPARE(view->SetImmediateUpdate(false), true);

    // Instant zoom and rectangle zoom must explicitly redraw even when their
    // caller already disabled immediate updates. The prior policy stays off.
    QKeyEvent spacePress(QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier);
    QCoreApplication::sendEvent(fixture.inputView.get(), &spacePress);
    QCOMPARE(counter->fullRedraws, 4);
    QKeyEvent spaceRelease(QEvent::KeyRelease, Qt::Key_Space, Qt::NoModifier);
    QCoreApplication::sendEvent(fixture.inputView.get(), &spaceRelease);
    QCOMPARE(counter->fullRedraws, 5);
    QKeyEvent controlPress(QEvent::KeyPress, Qt::Key_Control, Qt::ControlModifier);
    QCoreApplication::sendEvent(fixture.inputView.get(), &controlPress);
    fixture.sendMouse(QEvent::MouseButtonPress, {200, 150}, Qt::LeftButton, Qt::LeftButton);
    fixture.sendMouse(QEvent::MouseMove, {210, 160}, Qt::NoButton, Qt::LeftButton);
    fixture.sendMouse(QEvent::MouseMove, {400, 300}, Qt::NoButton, Qt::LeftButton);
    fixture.sendMouse(QEvent::MouseButtonRelease, {400, 300}, Qt::LeftButton);
    QCOMPARE(counter->fullRedraws, 6);
    QCOMPARE(view->SetImmediateUpdate(false), false);
#else
    QSKIP("Actual frame-entry statistics require OCCT 7.6 or newer");
#endif
}

void TestViewNavigation::navigationComputedPresentation_test()
{
#if OCC_VERSION_HEX >= 0x070800
    NavigationFixture fixture(false);
    fixture.controller->setNavigationStyle(View3dNavigationStyle::Mayo);
    auto view = fixture.guiDocument->v3dView();
    auto scene = fixture.guiDocument->graphicsScene();
    const TopoDS_Shape shape = BRepPrimAPI_MakeBox(10, 15, 20);
    BRepMesh_IncrementalMesh mesh(shape, .1);
    auto object = makeOccHandle<HlrShape>(shape);
    object->SetDisplayMode(AIS_WireFrame);
    object->Attributes()->SetTypeOfHLR(Prs3d_TOH_PolyAlgo);
    scene->addObject(object);
    view->SetComputedMode(true);
    view->FitAll();
    view->Update();
    QVERIFY(object->computations > 0);
    const gp_Dir initialDirection = object->lastDirection;
    fixture.inputView->deferredRedraw = true;
    const int framesBeforeShow = fixture.inputView->renderedFrames;
    fixture.inputView->show();
    QTRY_VERIFY(fixture.inputView->renderedFrames > framesBeforeShow);
    QCoreApplication::processEvents();
    const int computationsBefore = object->computations;
    const int framesBefore = fixture.inputView->renderedFrames;
    auto counter = makeOccHandle<FrameCounter>();
    OpenGlUtils::glContext(view)->SetFrameStats(counter);

    fixture.sendMouse(QEvent::MouseButtonPress, {250, 190}, Qt::LeftButton, Qt::LeftButton);
    for (int i = 0; i < 8; ++i)
        fixture.sendMouse(QEvent::MouseMove, {250 + 10 * i, 190 + 5 * i}, Qt::NoButton, Qt::LeftButton);
    fixture.sendMouse(QEvent::MouseButtonRelease, {320, 225}, Qt::LeftButton);
    QCOMPARE(counter->fullRedraws, 0);
    QCOMPARE(object->computations, computationsBefore);
    QTRY_VERIFY(fixture.inputView->renderedFrames > framesBefore);
    QCOMPARE(counter->fullRedraws, 1);
    QCOMPARE(object->computations, computationsBefore + 1);
    QVERIFY(!object->lastDirection.IsEqual(initialDirection, 1.e-9));
    QVERIFY(object->lastDirection.IsEqual(view->Camera()->Direction(), 1.e-9));
    QVERIFY(view->ComputedMode());

    // A normal refresh at rest must not redo the HLR computation. The pixels
    // must match an explicit OCCT Update() reference at the identical camera.
    const int framesAtRest = fixture.inputView->renderedFrames;
    fixture.inputView->redraw();
    QTRY_VERIFY(fixture.inputView->renderedFrames > framesAtRest);
    QCOMPARE(object->computations, computationsBefore + 1);
    Image_PixMap actualImage;
    Image_PixMap referenceImage;
    QVERIFY(view->ToPixMap(actualImage, 640, 480));
    view->Update();
    QVERIFY(view->ToPixMap(referenceImage, 640, 480));
    QCOMPARE(int(actualImage.Format()), int(referenceImage.Format()));
    QCOMPARE(actualImage.SizeX(), referenceImage.SizeX());
    QCOMPARE(actualImage.SizeY(), referenceImage.SizeY());
    const size_t rowBytes = actualImage.SizeX() * actualImage.SizePixelBytes();
    for (size_t row = 0; row < actualImage.SizeY(); ++row)
        QVERIFY(std::memcmp(actualImage.Row(row), referenceImage.Row(row), rowBytes) == 0);
#else
    QSKIP("HLR camera callback instrumentation requires OCCT 7.8 or newer");
#endif
}

} // namespace Mayo

QTEST_MAIN(Mayo::TestViewNavigation)
