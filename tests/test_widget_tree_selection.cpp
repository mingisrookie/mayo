/****************************************************************************
** Copyright (c) 2026, Mayo contributors
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#include "test_view_navigation.h"

#include "../src/app/interaction_trace.h"
#include "../src/app/widget_model_tree.h"
#include "../src/app/widget_model_tree_builder_xde.h"
#include "../src/app/widget_occ_view.h"
#include "../src/app/widget_occ_view_controller.h"
#include "../src/base/application.h"
#include "../src/base/application_item_selection_model.h"
#include "../src/base/caf_utils.h"
#include "../src/graphics/graphics_shape_object_driver.h"
#include "../src/graphics/graphics_utils.h"
#include "../src/gui/gui_application.h"
#include "../src/gui/gui_document.h"

#include <AIS_ConnectedInteractive.hxx>
#include <Aspect_Window.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <SelectMgr_Selection.hxx>
#include <TDataStd_Name.hxx>

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QTimer>
#include <QtGui/QMouseEvent>
#include <QtTest/QtTest>
#include <QtWidgets/QTreeWidget>
#include <QtWidgets/QTreeWidgetItemIterator>

#include <algorithm>
#include <memory>
#include <vector>

namespace Mayo {

OccHandle<Aspect_Window> graphicsCreateVirtualWindow(
        const OccHandle<Graphic3d_GraphicDriver>& driver, int width, int height);

namespace {

class TreeInputView : public QWidget, public IWidgetOccView {
public:
    explicit TreeInputView(const OccHandle<V3d_View>& view) : IWidgetOccView(view)
    {
        this->resize(800, 480);
        this->setMouseTracking(true);
        view->SetWindow(graphicsCreateVirtualWindow(view->Viewer()->Driver(), width(), height()));
        view->MustBeResized();
    }

    QWidget* widget() override { return this; }
    bool supportsWidgetOpacity() const override { return false; }
    void redraw() override
    {
        this->v3dView()->Redraw();
        this->signalFrameRendered.send();
    }
};

struct TreeFixture {
    ApplicationPtr app = makeOccHandle<Application>();
    GuiApplication guiApp{app};
    std::unique_ptr<WidgetModelTree> modelTree;
    QTreeWidget* tree = nullptr;
    DocumentPtr document;
    GuiDocument* guiDocument = nullptr;
    std::unique_ptr<TreeInputView> inputView;
    std::unique_ptr<WidgetOccViewController> controller;
    std::vector<ScopedSignalConnection> connections;
    int clicks = 0;
    bool clickHandled = false;

    explicit TreeFixture(bool progressive = true)
    {
        static const bool builderRegistered = [] {
            WidgetModelTree::addPrototypeBuilder(std::make_unique<WidgetModelTreeBuilder_Xde>());
            return true;
        }();
        Q_UNUSED(builderRegistered);
        guiApp.addGraphicsObjectDriver(makeOccHandle<GraphicsShapeObjectDriver>());
        modelTree = std::make_unique<WidgetModelTree>();
        modelTree->registerGuiApplication(&guiApp);
        modelTree->resize(420, 500);
        tree = modelTree->findChild<QTreeWidget*>();
        modelTree->show();
        document = app->newDocument();
        guiDocument = guiApp.findGuiDocument(document);
        guiDocument->setViewTrihedronMode(GuiDocument::ViewTrihedronMode::None);
        inputView = std::make_unique<TreeInputView>(guiDocument->v3dView());
        controller = std::make_unique<WidgetOccViewController>(inputView.get());
        const auto scene = guiDocument->graphicsScene();
        connections.emplace_back(controller->signalMouseMoved.connectSlot([this, scene](int x, int y) {
            scene->highlightAt(x, y, guiDocument->v3dView());
        }));
        connections.emplace_back(controller->signalMouseButtonClicked.connectSlot([this](Aspect_VKeyMouse button) {
            ++clicks;
            clickHandled = guiDocument->processViewMouseClick(button);
            if (clickHandled)
                inputView->redraw();
        }));
        connections.emplace_back(scene->signalRedrawRequested.connectSlot([this] { inputView->redraw(); }));
        connections.emplace_back(guiDocument->signalModelPublished.connectSlot([scene] {
            scene->setSelectionMode(GraphicsScene::SelectionMode::Single);
        }));
        InteractionTrace::registerView(inputView.get(), document->identifier(), [this] {
            return document->isLoading();
        });
        connections.emplace_back(inputView->signalFrameRendered.connectSlot([this] {
            InteractionTrace::frameRendered(inputView.get());
        }));
        if (progressive) {
            guiDocument->beginProgressiveLoading();
            document->setLoading(true);
            scene->setSelectionMode(GraphicsScene::SelectionMode::None);
        }
        QCoreApplication::processEvents();
    }

    ~TreeFixture()
    {
        connections.clear();
        controller.reset();
        inputView.reset();
        // There is no importer worker in this fixture. A failed assertion may
        // leave the loading flag on; ordinary close would only request cancel
        // and otherwise leave this cleanup loop waiting forever.
        while (app->documentCount() != 0) {
            const DocumentPtr doc = app->findDocumentByIndex(0);
            doc->setLoading(false);
            app->closeDocument(doc);
        }
    }

    QTreeWidgetItem* row(const DocumentPtr& doc, TreeNodeId id) const
    {
        for (QTreeWidgetItemIterator it(tree); *it; ++it) {
            const DocumentTreeNode node = WidgetModelTree::documentTreeNode(*it);
            if (node.document() == doc && node.id() == id)
                return *it;
        }
        return nullptr;
    }

    DocumentPtr addOtherDocument()
    {
        const char* phase = "creating second document";
        try {
            const DocumentPtr doc = app->newDocument();
            GuiDocument* guiDoc = guiApp.findGuiDocument(doc);
            const auto view = guiDoc->v3dView();
            phase = "binding second native view";
            view->SetWindow(graphicsCreateVirtualWindow(view->Viewer()->Driver(), 640, 480));
            view->MustBeResized();
            phase = "hiding second view cube";
            guiDoc->setViewTrihedronMode(GuiDocument::ViewTrihedronMode::None);
            return doc;
        }
        catch (const Standard_Failure& error) {
            qWarning("Selection fixture failed while %s: %s", phase, error.GetMessageString());
            throw;
        }
    }

    void click(const QPoint& point)
    {
        const auto send = [&](QEvent::Type type, Qt::MouseButton button, Qt::MouseButtons buttons) {
            QMouseEvent event(type, QPointF(point), QPointF(inputView->mapToGlobal(point)),
                              button, buttons, Qt::NoModifier);
            QCoreApplication::sendEvent(inputView.get(), &event);
        };
        send(QEvent::MouseMove, Qt::NoButton, Qt::NoButton);
        send(QEvent::MouseButtonPress, Qt::LeftButton, Qt::LeftButton);
        send(QEvent::MouseButtonRelease, Qt::LeftButton, Qt::NoButton);
    }

    QPoint project(const gp_Pnt& point) const
    {
        int x = 0;
        int y = 0;
        guiDocument->v3dView()->Convert(point.X(), point.Y(), point.Z(), x, y);
        return {x, y};
    }

    void frame()
    {
        guiDocument->v3dView()->SetProj(V3d_Zpos);
        GraphicsUtils::V3dView_fitAll(guiDocument->v3dView(), guiDocument->graphicsBoundingBox());
        inputView->redraw();
    }

    void finishMappings()
    {
        guiDocument->endProgressiveLoading();
        for (int i = 0; i < 1000 && guiDocument->hasPendingMappings(); ++i)
            guiDocument->processPendingMappings(1000., 1);
        document->setLoading(false);
        this->frame();
    }

    std::vector<TreeNodeId> selectedNodes() const
    {
        std::vector<TreeNodeId> result;
        guiDocument->graphicsScene()->foreachSelectedOwner([&](const GraphicsOwnerPtr& owner) {
            const auto object = GraphicsObjectPtr::DownCast(owner->Selectable());
            result.push_back(guiDocument->nodeFromGraphicsObject(object));
        });
        std::sort(result.begin(), result.end());
        return result;
    }

    void clickRow(QTreeWidgetItem* item)
    {
        tree->expandAll();
        tree->scrollToItem(item);
        QCoreApplication::processEvents();
        const QRect bounds = tree->visualItemRect(item);
        const QPoint point(std::min(bounds.left() + 90, bounds.right() - 24), bounds.center().y());
        QTest::mouseClick(tree->viewport(), Qt::LeftButton, Qt::NoModifier, point);
    }
};

TopLoc_Location translated(double x, double y = 0., double z = 0.)
{
    gp_Trsf transform;
    transform.SetTranslation(gp_Vec(x, y, z));
    return TopLoc_Location(transform);
}

TDF_Label makeRepeatedAssembly(const DocumentPtr& document, size_t subassemblyCount = 2)
{
    const auto shapes = document->xcaf().shapeTool();
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(10, 20, 30);
    BRepMesh_IncrementalMesh mesh(box, .1);
    const TDF_Label product = shapes->AddShape(box, false);
    TDataStd_Name::Set(product, "Shared product");
    const TDF_Label nested = shapes->NewShape();
    TDataStd_Name::Set(nested, "Repeated subassembly");
    shapes->AddComponent(nested, product, translated(0));
    shapes->AddComponent(nested, product, translated(40));
    const TDF_Label root = shapes->NewShape();
    TDataStd_Name::Set(root, "Selection fixture");
    for (size_t i = 0; i < subassemblyCount; ++i)
        shapes->AddComponent(root, nested, translated(100. * i));
    const TDF_Label colored = shapes->AddComponent(root, product, translated(100. * subassemblyCount));
    document->xcaf().colorTool()->SetColor(colored, Quantity_NOC_RED, XCAFDoc_ColorGen);
    shapes->UpdateAssemblies();
    return root;
}

struct Occurrence {
    TreeNodeId id = 0;
    gp_Pnt pick;
};

std::vector<Occurrence> occurrences(const DocumentPtr& document, TreeNodeId root)
{
    std::vector<Occurrence> result;
    const auto& tree = document->modelTree();
    traverseTree(root, tree, [&](TreeNodeId id) {
        if (!tree.nodeIsLeaf(id))
            return;
        const TreeNodeId parent = tree.nodeParent(id);
        const TreeNodeId occurrenceId = parent != 0 && XCaf::isShapeReference(tree.nodeData(parent)) ? parent : id;
        const auto location = XCaf::shapeAbsoluteLocation(tree, id);
        result.push_back({occurrenceId, gp_Pnt(5, 10, 30).Transformed(location.Transformation())});
    });
    std::sort(result.begin(), result.end(), [](const Occurrence& first, const Occurrence& second) {
        return first.pick.X() < second.pick.X();
    });
    return result;
}

TreeNodeId addBox(const DocumentPtr& document, double x = 0.)
{
    try {
        TopoDS_Shape box = BRepPrimAPI_MakeBox(gp_Pnt(x, 0, 0), 10, 20, 30);
        BRepMesh_IncrementalMesh mesh(box, .1);
        const TDF_Label label = document->newEntityShapeLabel();
        document->xcaf().setShape(label, box);
        document->addEntityTreeNode(label);
        return document->allEntityNodeIds().back();
    }
    catch (const Standard_Failure& error) {
        qWarning("Selection fixture failed while adding box to document %d: %s",
                 document->identifier(), error.GetMessageString());
        throw;
    }
}

} // namespace

void TestViewNavigation::modelTreeRepeatedInstanceSelection_test()
{
    TreeFixture fixture;
    QVERIFY(fixture.tree);
    fixture.document->addEntityTreeNode(makeRepeatedAssembly(fixture.document));
    const TreeNodeId root = fixture.document->firstEntityNodeId();
    const auto instances = occurrences(fixture.document, root);
    QCOMPARE(instances.size(), size_t(5));
    // These two occurrences have the same component label inside a shared
    // subassembly, but different paths, locations and visible tree rows.
    QCOMPARE(fixture.document->modelTree().nodeData(instances[0].id),
             fixture.document->modelTree().nodeData(instances[2].id));
    QVERIFY(instances[0].id != instances[2].id);
    fixture.finishMappings();
    QTRY_VERIFY_WITH_TIMEOUT(!fixture.modelTree->hasPendingPopulation(fixture.document->identifier()), 3000);
    QCOMPARE(fixture.guiDocument->finalMappedCount(), size_t(5));
    QVERIFY(!fixture.document->isLoading());
    QVERIFY(fixture.guiDocument->isModelPublished());
    // Restoring Single after loading must leave every object's mode 0 active.
    fixture.guiDocument->graphicsScene()->setSelectionMode(GraphicsScene::SelectionMode::None);
    fixture.guiDocument->graphicsScene()->setSelectionMode(GraphicsScene::SelectionMode::Single);
    fixture.guiDocument->foreachGraphicsObject(root, [&](GraphicsObjectPtr object) {
        int active = 0;
        fixture.guiDocument->graphicsScene()->foreachActiveSelectionMode(object, [&](int mode) {
            if (mode == 0)
                ++active;
        });
        QCOMPARE(active, 1);
        QVERIFY2(object->HasSelection(0), "Mode 0 was listed but SelectMgr never computed the object's selection");
        QVERIFY(!object->Selection(0)->IsEmpty());
        QVERIFY(object->GlobalSelOwner());
    });

    auto selection = fixture.guiApp.selectionModel();
    int selectionEvents = 0;
    std::vector<ApplicationItem> lastAdded;
    std::vector<ApplicationItem> lastRemoved;
    ScopedSignalConnection selectionConnection(selection->signalChanged.connectSlot(
        [&](gsl::span<const ApplicationItem> added, gsl::span<const ApplicationItem> removed) {
            ++selectionEvents;
            lastAdded.assign(added.begin(), added.end());
            lastRemoved.assign(removed.begin(), removed.end());
            // Notifications observe the complete new state, never old+new.
            for (const auto& item : removed)
                QVERIFY(!selection->isSelected(item));
            for (const auto& item : added)
                QVERIFY(selection->isSelected(item));
        }));

    for (const Occurrence& instance : instances) {
        const QPoint point = fixture.project(instance.pick);
        fixture.guiDocument->graphicsScene()->highlightAt(point.x(), point.y(), fixture.guiDocument->v3dView());
        const auto owner = fixture.guiDocument->graphicsScene()->currentHighlightedOwner();
        QVERIFY2(owner, "A final placed instance has no real OCCT sensitive owner at its visible surface");
        QCOMPARE(fixture.guiDocument->nodeFromGraphicsObject(GraphicsObjectPtr::DownCast(owner->Selectable())), instance.id);
        const int eventsBefore = selectionEvents;
        const size_t treeEventsBefore = fixture.modelTree->selectionSyncStatistics().events;
        fixture.click(point);
        QVERIFY(fixture.clickHandled);
        QCOMPARE(selectionEvents, eventsBefore + 1);
        QCOMPARE(fixture.modelTree->selectionSyncStatistics().events, treeEventsBefore + 1);
        QCOMPARE(selection->selectedItems().size(), std::ptrdiff_t(1));
        QCOMPARE(selection->selectedItems().front().documentTreeNode().id(), instance.id);
        QVERIFY(fixture.selectedNodes() == std::vector<TreeNodeId>{instance.id});
        QTreeWidgetItem* row = fixture.row(fixture.document, instance.id);
        QVERIFY(row);
        QVERIFY(row->isSelected());
        QCOMPARE(fixture.tree->selectedItems().size(), 1);
        QCOMPARE(fixture.tree->currentItem(), row);
        for (auto parent = row->parent(); parent; parent = parent->parent())
            QVERIFY(parent->isExpanded());
    }
    QCOMPARE(lastAdded.size(), size_t(1));
    QCOMPARE(lastRemoved.size(), size_t(1));
    QCOMPARE(fixture.clicks, 5);
    QDir().mkpath(QStringLiteral("tests/outputs/view-navigation"));
    QCoreApplication::processEvents();
    QVERIFY(fixture.modelTree->grab().save(QStringLiteral("tests/outputs/view-navigation/model-tree-selection.png")));

    // A real tree click must select the corresponding connected instance,
    // including the separate colored-instance presentation.
    for (const size_t index : {size_t(0), size_t(2), size_t(4)}) {
        fixture.clickRow(fixture.row(fixture.document, instances[index].id));
        QVERIFY(fixture.selectedNodes() == std::vector<TreeNodeId>{instances[index].id});
        QCOMPARE(selection->selectedItems().size(), std::ptrdiff_t(1));
        QCOMPARE(selection->selectedItems().front().documentTreeNode().id(), instances[index].id);
    }

    // Ancestor/child overlap is a set operation. Removing the child must not
    // toggle off an instance which is still selected through its assembly.
    const ApplicationItem rootItem(DocumentTreeNode(fixture.document, root));
    const ApplicationItem childItem(DocumentTreeNode(fixture.document, instances[0].id));
    const std::vector<ApplicationItem> overlap{rootItem, childItem};
    selection->replace(overlap);
    QCOMPARE(fixture.selectedNodes().size(), size_t(5));
    selection->remove(childItem);
    QCOMPARE(fixture.selectedNodes().size(), size_t(5));
    const int noChangeBefore = selectionEvents;
    const std::vector<ApplicationItem> duplicateRoot{rootItem, rootItem};
    selection->replace(duplicateRoot);
    QCOMPARE(selectionEvents, noChangeBefore);
    selection->replace(selection->selectedItems());
    QCOMPARE(selectionEvents, noChangeBefore);
    selection->clear();
    QVERIFY(fixture.selectedNodes().empty());

    // Replacing this scene's selection must preserve selections in another
    // document, including when clicking empty space in this view.
    const char* phase = "creating another document";
    try {
        const DocumentPtr otherDocument = fixture.addOtherDocument();
        phase = "adding another document's box";
        const TreeNodeId otherId = addBox(otherDocument);
        const ApplicationItem otherItem(DocumentTreeNode(otherDocument, otherId));
        phase = "selecting another document's box";
        selection->add(otherItem);
        phase = "picking original document while another is selected";
        fixture.click(fixture.project(instances[1].pick));
        QVERIFY(selection->isSelected(otherItem));
        QCOMPARE(selection->selectedItems().size(), std::ptrdiff_t(2));
        phase = "picking empty space while another document is selected";
        fixture.click(QPoint(3, 3));
        QCOMPARE(selection->selectedItems().size(), std::ptrdiff_t(1));
        QVERIFY(selection->isSelected(otherItem));
    }
    catch (const Standard_Failure& error) {
        qWarning("Repeated-instance test failed while %s: %s", phase, error.GetMessageString());
        throw;
    }
}

void TestViewNavigation::modelTreePublishedLoadingSelection_test()
{
    const char* phase = "creating loading fixture";
    try {
    TreeFixture fixture;
    phase = "creating other document";
    const DocumentPtr otherDocument = fixture.addOtherDocument();
    phase = "adding other document's box";
    const TreeNodeId otherId = addBox(otherDocument);
    QVERIFY(fixture.modelTree->isEnabled());
    QVERIFY(fixture.tree->isEnabled());
    QCOMPARE(fixture.tree->topLevelItemCount(), 2);
    QVERIFY(fixture.tree->topLevelItem(0)->isDisabled());
    QVERIFY(!fixture.tree->topLevelItem(1)->isDisabled());
    QCOMPARE(fixture.tree->topLevelItem(0)->childCount(), 0);
    QVERIFY(!fixture.guiDocument->isModelPublished());
    phase = "selecting other document from tree";
    fixture.clickRow(fixture.row(otherDocument, otherId));
    QVERIFY(fixture.guiApp.selectionModel()->isSelected(ApplicationItem(DocumentTreeNode(otherDocument, otherId))));

    // Source nodes are added only at the ownership handoff, followed by the
    // publication signal. Preview-only loading has no fabricated instance map.
    phase = "publishing loading assembly";
    fixture.document->addEntityTreeNode(makeRepeatedAssembly(fixture.document));
    const auto instances = occurrences(fixture.document, fixture.document->firstEntityNodeId());
    QCOMPARE(instances.size(), size_t(5));
    fixture.guiDocument->endProgressiveLoading();
    QVERIFY(fixture.document->isLoading());
    QVERIFY(fixture.guiDocument->isModelPublished());
    QVERIFY(!fixture.tree->topLevelItem(0)->isDisabled());
    phase = "mapping first final occurrence";
    fixture.guiDocument->processPendingMappings(1000., 1);
    QCOMPARE(fixture.guiDocument->finalMappedCount(), size_t(1));
    QVERIFY(fixture.guiDocument->hasPendingMappings());
    fixture.frame();

    // The first final occurrence is already pickable, even if its budgeted
    // tree row has not run yet. Building that row must restore the selection.
    QVERIFY(!fixture.row(fixture.document, instances[0].id));
    phase = "picking first published occurrence";
    fixture.click(fixture.project(instances[0].pick));
    QVERIFY(fixture.selectedNodes() == std::vector<TreeNodeId>{instances[0].id});
    QVERIFY(fixture.guiApp.selectionModel()->isSelected(ApplicationItem(DocumentTreeNode(fixture.document, instances[0].id))));
    phase = "restoring selection in delayed tree row";
    QTRY_VERIFY_WITH_TIMEOUT(fixture.row(fixture.document, instances[0].id), 3000);
    QVERIFY(fixture.row(fixture.document, instances[0].id)->isSelected());
    QTRY_VERIFY_WITH_TIMEOUT(!fixture.modelTree->hasPendingPopulation(fixture.document->identifier()), 3000);
    QVERIFY(fixture.document->isLoading());
    phase = "selecting mapped occurrence from loading tree";
    fixture.clickRow(fixture.row(fixture.document, instances[0].id));
    QVERIFY(fixture.selectedNodes() == std::vector<TreeNodeId>{instances[0].id});

    // A visible final tree row may precede its presentation. Remember its
    // selection and apply it exactly once when that occurrence is mapped.
    phase = "selecting pending occurrence from loading tree";
    fixture.clickRow(fixture.row(fixture.document, instances.back().id));
    QVERIFY(fixture.selectedNodes().empty());
    QVERIFY(fixture.guiApp.selectionModel()->isSelected(ApplicationItem(DocumentTreeNode(fixture.document, instances.back().id))));
    phase = "mapping selected pending occurrence";
    for (int i = 0; i < 100 && fixture.guiDocument->hasPendingMappings(); ++i)
        fixture.guiDocument->processPendingMappings(1000., 1);
    QVERIFY(!fixture.guiDocument->hasPendingMappings());
    QVERIFY(fixture.document->isLoading());
    QVERIFY(fixture.selectedNodes() == std::vector<TreeNodeId>{instances.back().id});
    fixture.document->setLoading(false);
    QVERIFY(!fixture.tree->topLevelItem(0)->isDisabled());
    QVERIFY(fixture.tree->topLevelItem(0)->toolTip(0).isEmpty());

    // Hide a published assembly between population slices. Rows built later
    // must inherit Off without replaying their default Checked as a user edit.
    phase = "creating visibility fixture";
    TreeFixture visibilityFixture;
    visibilityFixture.document->addEntityTreeNode(makeRepeatedAssembly(visibilityFixture.document, 128));
    const TreeNodeId visibilityRoot = visibilityFixture.document->firstEntityNodeId();
    bool hideQueued = false;
    bool hiddenWhilePending = false;
    const QMetaObject::Connection rowConnection = QObject::connect(
        visibilityFixture.tree->model(), &QAbstractItemModel::rowsInserted,
        visibilityFixture.modelTree.get(), [&] {
            if (hideQueued)
                return;
            hideQueued = true;
            QTimer::singleShot(0, visibilityFixture.modelTree.get(), [&] {
                QTreeWidgetItem* rootRow = visibilityFixture.row(visibilityFixture.document, visibilityRoot);
                hiddenWhilePending = rootRow && visibilityFixture.modelTree->hasPendingPopulation(
                    visibilityFixture.document->identifier());
                if (rootRow)
                    rootRow->setCheckState(0, Qt::Unchecked);
            });
        });
    phase = "populating hidden assembly rows";
    visibilityFixture.guiDocument->endProgressiveLoading();
    QTRY_VERIFY_WITH_TIMEOUT(!visibilityFixture.modelTree->hasPendingPopulation(
        visibilityFixture.document->identifier()), 3000);
    QObject::disconnect(rowConnection);
    QVERIFY(hiddenWhilePending);
    QCOMPARE(visibilityFixture.guiDocument->nodeVisibleState(visibilityRoot), CheckState::Off);
    const auto hiddenInstances = occurrences(visibilityFixture.document, visibilityRoot);
    QCOMPARE(hiddenInstances.size(), size_t(257));
    for (const Occurrence& instance : hiddenInstances) {
        QTreeWidgetItem* row = visibilityFixture.row(visibilityFixture.document, instance.id);
        QVERIFY(row);
        QCOMPARE(row->checkState(0), Qt::Unchecked);
        QCOMPARE(visibilityFixture.guiDocument->nodeVisibleState(instance.id), CheckState::Off);
    }
    phase = "mapping hidden assembly";
    for (int i = 0; i < 1000 && visibilityFixture.guiDocument->hasPendingMappings(); ++i)
        visibilityFixture.guiDocument->processPendingMappings(1000., 4);
    QVERIFY(!visibilityFixture.guiDocument->hasPendingMappings());
    visibilityFixture.guiDocument->foreachGraphicsObject(visibilityRoot, [&](GraphicsObjectPtr object) {
        QVERIFY(!visibilityFixture.guiDocument->graphicsScene()->isObjectVisible(object));
    });
    }
    catch (const Standard_Failure& error) {
        qWarning("Published-loading test failed while %s: %s", phase, error.GetMessageString());
        throw;
    }
}

void TestViewNavigation::modelTreeSelectionIndexLifecycle_test()
{
    const char* phase = "creating legacy fixture";
    try {
    TreeFixture fixture(false);
    // Regular imports also hold isLoading=true while final rows are published.
    // Their explicit source handoff must allow the ordinary mapEntity FitAll.
    fixture.document->setLoading(true);
    QVERIFY(!fixture.guiDocument->isModelPublished());
    fixture.guiDocument->notifyModelPublished();
    QVERIFY(fixture.guiDocument->isModelPublished());
    phase = "mapping ordinary import after source handoff";
    const TreeNodeId first = addBox(fixture.document, 10000.);
    const QPoint fittedPoint = fixture.project(gp_Pnt(10005., 10., 30.));
    QVERIFY(fittedPoint.x() >= 0 && fittedPoint.x() < fixture.inputView->width());
    QVERIFY(fittedPoint.y() >= 0 && fittedPoint.y() < fixture.inputView->height());
    QVERIFY(!fixture.guiDocument->graphicsBoundingBox(
        GuiDocument::OnlySelectedGraphics | GuiDocument::OnlyVisibleGraphics).IsVoid());
    fixture.document->setLoading(false);
    QTRY_VERIFY_WITH_TIMEOUT(!fixture.modelTree->hasPendingPopulation(fixture.document->identifier()), 3000);
    const TreeNodeId second = addBox(fixture.document, 10040.);
    QCOMPARE(fixture.row(fixture.document, second)->checkState(0), Qt::Checked);
    fixture.frame();
    auto selection = fixture.guiApp.selectionModel();
    const ApplicationItem firstItem(DocumentTreeNode(fixture.document, first));
    const ApplicationItem secondItem(DocumentTreeNode(fixture.document, second));
    selection->add(firstItem);
    QVERIFY(fixture.row(fixture.document, first)->isSelected());
    phase = "removing selected entity";
    fixture.document->destroyEntity(first);
    QVERIFY(!fixture.row(fixture.document, first));
    selection->replace({&secondItem, 1});
    QVERIFY(fixture.row(fixture.document, second)->isSelected());
    selection->replace({&firstItem, 1});
    QVERIFY(fixture.tree->selectedItems().empty());

    phase = "adding replacement entity";
    const TreeNodeId third = addBox(fixture.document, 80.);
    QVERIFY(third != first);
    QCOMPARE(fixture.row(fixture.document, third)->checkState(0), Qt::Checked);
    const ApplicationItem thirdItem(DocumentTreeNode(fixture.document, third));
    selection->replace({&thirdItem, 1});
    QCOMPARE(WidgetModelTree::documentTreeNode(fixture.tree->currentItem()).id(), third);
    QVERIFY(fixture.selectedNodes() == std::vector<TreeNodeId>{third});

    phase = "creating second document for index lifecycle";
    const DocumentPtr otherDocument = fixture.addOtherDocument();
    const TreeNodeId otherId = addBox(otherDocument);
    QCOMPARE(otherId, first);
    const ApplicationItem otherItem(DocumentTreeNode(otherDocument, otherId));
    phase = "selecting second document for index lifecycle";
    selection->add(otherItem);
    QVERIFY(fixture.row(otherDocument, otherId)->isSelected());
    selection->remove(otherItem);
    phase = "closing second document for index lifecycle";
    fixture.app->closeDocument(otherDocument);
    QCOMPARE(fixture.tree->topLevelItemCount(), 1);
    QVERIFY(fixture.row(fixture.document, third)->isSelected());
    selection->replace({&secondItem, 1});
    QVERIFY(fixture.row(fixture.document, second)->isSelected());
    QCOMPARE(WidgetModelTree::documentTreeNode(fixture.tree->currentItem()).document(), fixture.document);
    }
    catch (const Standard_Failure& error) {
        qWarning("Selection index test failed while %s: %s", phase, error.GetMessageString());
        throw;
    }
}

} // namespace Mayo
