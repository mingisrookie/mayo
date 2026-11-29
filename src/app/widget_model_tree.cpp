/****************************************************************************
** Copyright (c) 2016, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#include "widget_model_tree.h"

#include "../base/application.h"
#include "../base/application_item_selection_model.h"
#include "../base/document.h"
#include "../gui/gui_application.h"
#include "../qtcommon/filepath_conv.h"
#include "../qtcommon/qtcore_utils.h"
#include "interaction_trace.h"
#include "item_view_buttons.h"
#include "theme.h"
#include "app_module.h"
#include "widget_model_tree_builder.h"

#include <QtCore/QtDebug>
#include <QtCore/QMetaType>
#include <QtCore/QPointer>
#include <QtCore/QTimer>
#include <QtCore/QElapsedTimer>
#include <QtCore/QSignalBlocker>
#include <QtGui/QMouseEvent>
#include <QtWidgets/QTreeWidget>
#include <QtWidgets/QTreeWidgetItemIterator>

#include <gsl/util>
#include <cassert>
#include <exception>
#include <memory>
#include <unordered_map>

Q_DECLARE_METATYPE(Mayo::DocumentPtr)
Q_DECLARE_METATYPE(Mayo::DocumentTreeNode)

namespace Mayo::Internal {

static std::vector<WidgetModelTree::BuilderPtr>& arrayPrototypeBuilder()
{
    static std::vector<WidgetModelTree::BuilderPtr> vecPtrBuilder;
    if (vecPtrBuilder.empty())
        vecPtrBuilder.emplace_back(std::make_unique<WidgetModelTreeBuilder>()); // Fallback

    return vecPtrBuilder;
}

class TreeWidget : public QTreeWidget {
public:
    using QTreeWidget::QTreeWidget; // Inherit QTreeWidget constructors

    QModelIndex indexFromItem(QTreeWidgetItem* item, int column = 0) const {
        return QTreeWidget::indexFromItem(item, column);
    }

    QTreeWidgetItem* itemFromIndex(const QModelIndex& index) const {
        return QTreeWidget::itemFromIndex(index);
    }

protected:
    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->buttons().testFlag(Qt::RightButton)) {
        }
        else {
            QTreeWidget::mousePressEvent(event);
        }
    }
};

} // namespace Mayo::Internal

#include "ui_widget_model_tree.h"

namespace Mayo::Internal {

enum TreeItemRole {
    TreeItemTypeRole = Qt::UserRole + 1,
    TreeItemDocumentRole,
    TreeItemDocumentTreeNodeRole
};

enum TreeItemType {
    TreeItemType_Unknown = 0,
    TreeItemType_Document = 0x01,
    TreeItemType_DocumentTreeNode = 0x02,
    TreeItemType_DocumentEntity = 0x10 | TreeItemType_DocumentTreeNode
};

static TreeItemType treeItemType(const QTreeWidgetItem* treeItem)
{
    const QVariant varType = treeItem->data(0, TreeItemTypeRole);
    return varType.isValid() ?
               static_cast<Internal::TreeItemType>(varType.toInt()) :
               Internal::TreeItemType_Unknown
        ;
}

static DocumentPtr treeItemDocument(const QTreeWidgetItem* treeItem)
{
    //Expects(treeItemType(treeItem) == TreeItemType_Document);
    const QVariant var = treeItem->data(0, TreeItemDocumentRole);
    return var.isValid() ? var.value<DocumentPtr>() : DocumentPtr();
}

static DocumentTreeNode treeItemDocumentTreeNode(const QTreeWidgetItem* treeItem)
{
    //Expects(treeItemType(treeItem) & TreeItemType_DocumentTreeNode);
    const QVariant var = treeItem->data(0, TreeItemDocumentTreeNodeRole);
    return var.isValid() ? var.value<DocumentTreeNode>() : DocumentTreeNode::null();
}

static void setTreeItemDocument(QTreeWidgetItem* treeItem, const DocumentPtr& doc)
{
    treeItem->setData(0, TreeItemTypeRole, Internal::TreeItemType_Document);
    treeItem->setData(0, TreeItemDocumentRole, QVariant::fromValue(doc));
}

static void setTreeItemDocumentTreeNode(QTreeWidgetItem* treeItem, const DocumentTreeNode& node)
{
    const TreeItemType treeItemType =
        node.isEntity() ? TreeItemType_DocumentEntity : TreeItemType_DocumentTreeNode;
    treeItem->setData(0, TreeItemTypeRole, treeItemType);
    treeItem->setData(0, TreeItemDocumentTreeNodeRole, QVariant::fromValue(node));
}

static ApplicationItem toApplicationItem(const QTreeWidgetItem* treeItem)
{
    const TreeItemType type = Internal::treeItemType(treeItem);
    if (type == TreeItemType_Document)
        return ApplicationItem(Internal::treeItemDocument(treeItem));
    else if (type & TreeItemType_DocumentTreeNode)
        return ApplicationItem(Internal::treeItemDocumentTreeNode(treeItem));

    return ApplicationItem();
}

} // namespace Mayo::Internal


namespace Mayo {

WidgetModelTree::WidgetModelTree(QWidget* widget)
    : QWidget(widget),
      m_ui(new Ui_WidgetModelTree)
{
    m_ui->setupUi(this);
    m_ui->treeWidget_Model->setUniformRowHeights(true);
    for (const BuilderPtr& ptrBuilder : Internal::arrayPrototypeBuilder()) {
        m_vecBuilder.push_back(ptrBuilder->clone());
        m_vecBuilder.back()->setTreeWidget(m_ui->treeWidget_Model);
    }

    // Add action "Remove item from document"
    auto modelTreeBtns = new ItemViewButtons(m_ui->treeWidget_Model, this);
    constexpr int idBtnRemove = 1;
    modelTreeBtns->addButton(
        idBtnRemove, mayoTheme()->icon(Theme::Icon::Cross), tr("Remove from document")
    );
    modelTreeBtns->setButtonDetection(
        idBtnRemove, Internal::TreeItemTypeRole, QVariant{Internal::TreeItemType_DocumentEntity}
    );
    modelTreeBtns->setButtonDisplayColumn(idBtnRemove, 0);
    modelTreeBtns->setButtonDisplayModes(idBtnRemove, ItemViewButtons::DisplayOnDetection);
    modelTreeBtns->setButtonItemSide(idBtnRemove, ItemViewButtons::ItemRightSide);
    const int iconSize = this->style()->pixelMetric(QStyle::PM_ListViewIconSize);
    modelTreeBtns->setButtonIconSize(idBtnRemove, QSize(iconSize * 0.66, iconSize * 0.66));
    modelTreeBtns->installDefaultItemDelegate();
    QObject::connect(
        modelTreeBtns, &ItemViewButtons::buttonClicked,
        this, [=](int btnId, const QModelIndex& index) {
            if (btnId == idBtnRemove && index.isValid()) {
                const QTreeWidgetItem* treeItem = m_ui->treeWidget_Model->itemFromIndex(index);
                const DocumentTreeNode entityNode = Internal::treeItemDocumentTreeNode(treeItem);
                if (entityNode.isValid() && !entityNode.document()->isLoading())
                    entityNode.document()->destroyEntity(entityNode.id());
            }
    });

    this->connectTreeModelDataChanged(true);
    m_populationTimer = new QTimer(this);
    m_populationTimer->setInterval(1);
    QObject::connect(m_populationTimer, &QTimer::timeout, this, &WidgetModelTree::processPendingPopulation);
}

WidgetModelTree::~WidgetModelTree()
{
    m_connections.clear();
    m_populationTimer->stop();
    m_pendingPopulation.clear();
    delete m_ui;
}

void WidgetModelTree::refreshItemText(const ApplicationItem& appItem)
{
    if (appItem.isDocument()) {
        const DocumentPtr doc = appItem.document();
        QTreeWidgetItem* treeItem = this->findTreeItem(doc);
        if (treeItem)
            this->findSupportBuilder(doc)->refreshTextTreeItem(doc, treeItem);
    }
    else if (appItem.isDocumentTreeNode()) {
        const DocumentTreeNode& node = appItem.documentTreeNode();
        QTreeWidgetItem* treeItemDocItem = this->findTreeItem(node);
        if (treeItemDocItem)
            this->findSupportBuilder(node)->refreshTextTreeItem(node, treeItemDocItem);
    }
}

void WidgetModelTree::registerGuiApplication(GuiApplication* guiApp)
{
    if (m_guiApp == guiApp)
        return;

    m_connections.clear();
    m_guiApp = guiApp;
    auto app = guiApp->application();
    m_connections.emplace_back(app->signalDocumentAdded.connectSlot(&WidgetModelTree::onDocumentAdded, this));
    m_connections.emplace_back(app->signalDocumentAboutToClose.connectSlot(&WidgetModelTree::onDocumentAboutToClose, this));
    m_connections.emplace_back(app->signalDocumentNameChanged.connectSlot(&WidgetModelTree::onDocumentNameChanged, this));
    m_connections.emplace_back(app->signalDocumentEntityAdded.connectSlot(&WidgetModelTree::onDocumentEntityAdded, this));
    m_connections.emplace_back(app->signalDocumentEntityAboutToBeDestroyed.connectSlot(&WidgetModelTree::onDocumentEntityAboutToBeDestroyed, this));

    m_connections.emplace_back(m_guiApp->selectionModel()->signalChanged.connectSlot(&WidgetModelTree::onApplicationItemSelectionModelChanged, this));
    m_connections.emplace_back(m_guiApp->signalGuiDocumentAdded.connectSlot([=](GuiDocument* guiDoc) {
        m_connections.emplace_back(guiDoc->signalNodesVisibilityChanged.connectSlot([=](const GuiDocument::MapVisibilityByTreeNodeId& mapNodeId) {
            this->onNodesVisibilityChanged(guiDoc, mapNodeId);
        }));
        m_connections.emplace_back(guiDoc->signalModelPublished.connectSlot([this] {
            this->updateLoadingState();
        }));
    }));

    this->connectTreeWidgetDocumentSelectionChanged(true);
}

WidgetModelTree_UserActions WidgetModelTree::createUserActions(QObject* parent)
{
    WidgetModelTree_UserActions userActions;
    std::vector<WidgetModelTree_UserActions::FunctionSyncItems> vecFnSyncItems;
    for (const BuilderPtr& builder : m_vecBuilder) {
        const WidgetModelTree_UserActions subUserActions = builder->createUserActions(parent);
        for (QAction* action : subUserActions.items)
            userActions.items.push_back(action);

        if (subUserActions.fnSyncItems)
            vecFnSyncItems.push_back(std::move(subUserActions.fnSyncItems));
    }

    userActions.fnSyncItems = [=]{
        for (const WidgetModelTree_UserActions::FunctionSyncItems& fn : vecFnSyncItems)
            fn();
    };
    return userActions;
}

void WidgetModelTree::addPrototypeBuilder(BuilderPtr builder)
{
    Internal::arrayPrototypeBuilder().push_back(std::move(builder));
}

DocumentTreeNode WidgetModelTree::documentTreeNode(const QTreeWidgetItem* treeItem)
{
    return Internal::treeItemDocumentTreeNode(treeItem);
}

void WidgetModelTree::setDocumentTreeNode(QTreeWidgetItem* treeItem, const DocumentTreeNode& node)
{
    Internal::setTreeItemDocumentTreeNode(treeItem, node);
    // Resumable builders attach each row before assigning its occurrence id.
    // Index that exact id immediately; repeated product labels are not keys.
    QTreeWidget* tree = treeItem->treeWidget();
    auto owner = tree ? qobject_cast<WidgetModelTree*>(tree->parentWidget()) : nullptr;
    if (owner)
        owner->indexTreeItem(treeItem);
}

void WidgetModelTree::setDocument(QTreeWidgetItem* treeItem, const DocumentPtr& doc)
{
    Internal::setTreeItemDocument(treeItem, doc);
}

bool WidgetModelTree::holdsDocument(const QTreeWidgetItem* treeItem)
{
    return Internal::treeItemType(treeItem) == Internal::TreeItemType_Document;
}

bool WidgetModelTree::holdsDocumentTreeNode(const QTreeWidgetItem* treeItem)
{
    return Internal::treeItemType(treeItem) & Internal::TreeItemType_DocumentTreeNode;
}

void WidgetModelTree::onDocumentAdded(const DocumentPtr& doc)
{
    auto treeItem = this->findSupportBuilder(doc)->createTreeItem(doc);
    Internal::setTreeItemDocument(treeItem, doc);
    Q_ASSERT(Internal::treeItemDocument(treeItem) == doc);
    m_ui->treeWidget_Model->addTopLevelItem(treeItem);
    m_documentItems[doc->identifier()] = treeItem;
    const QPointer<WidgetModelTree> guardedThis(this);
    doc->signalLoadingChanged.connectSlot([guardedThis](bool) {
        if (guardedThis)
            guardedThis->updateLoadingState();
    });
    this->updateLoadingState();
}

void WidgetModelTree::updateLoadingState()
{
    // Keep scrolling and other documents available. A loading document stays
    // protected only until the importer releases its source XDE model. Its
    // already-published rows can be used during budgeted final population.
    this->setEnabled(true);
    for (const auto& entry : m_documentItems) {
        QTreeWidgetItem* item = entry.second;
        const DocumentPtr doc = Internal::treeItemDocument(item);
        item->setDisabled(!this->canInteractWithDocument(doc));
        if (doc->isLoading() && item->isDisabled()) {
            item->setToolTip(0, tr("Geometry is still being converted. The model hierarchy becomes available when conversion is complete."));
        }
        else if (doc->isLoading()) {
            item->setToolTip(0, tr("The model hierarchy is available. Final presentations are still being prepared."));
        }
        else {
            item->setToolTip(0, filepathTo<QString>(doc->filePath()));
        }
    }
}

bool WidgetModelTree::canInteractWithDocument(const DocumentPtr& doc) const
{
    if (!doc || !m_guiApp)
        return false;
    const GuiDocument* guiDoc = m_guiApp->findGuiDocument(doc);
    return guiDoc ? guiDoc->isModelPublished() : !doc->isLoading();
}

void WidgetModelTree::onDocumentAboutToClose(const DocumentPtr& doc)
{
    const auto id = doc->identifier();
    m_pendingPopulation.erase(std::remove_if(m_pendingPopulation.begin(), m_pendingPopulation.end(),
        [=](const PendingPopulation& job) { return job.docId == id; }), m_pendingPopulation.end());
    m_populationErrors.erase(id);
    QTreeWidgetItem* documentItem = this->findTreeItem(doc);
    m_documentItems.erase(id);
    m_nodeItems.erase(id);
    // Qt can emit selection changes during row destruction. No callback may
    // find a stale pointer to a row which is already being removed.
    delete documentItem;
    this->updateLoadingState();
}

void WidgetModelTree::onDocumentNameChanged(const DocumentPtr& doc, const std::string& /*name*/)
{
    QTreeWidgetItem* treeItem = this->findTreeItem(doc);
    if (treeItem)
        this->findSupportBuilder(doc)->refreshTextTreeItem(doc, treeItem);
}

QTreeWidgetItem* WidgetModelTree::loadDocumentEntity(const DocumentTreeNode& node)
{
    Expects(node.isEntity());
    auto treeItem = this->findSupportBuilder(node)->createTreeItem(node);
    Internal::setTreeItemDocumentTreeNode(treeItem, node);
    return treeItem;
}

QTreeWidgetItem* WidgetModelTree::findTreeItem(const DocumentPtr& doc) const
{
    if (!doc)
        return nullptr;
    const auto found = m_documentItems.find(doc->identifier());
    return found != m_documentItems.end() ? found->second : nullptr;
}

QTreeWidgetItem* WidgetModelTree::findTreeItem(const DocumentTreeNode& node) const
{
    if (!node.isValid())
        return nullptr;
    const auto doc = m_nodeItems.find(node.document()->identifier());
    if (doc == m_nodeItems.end())
        return nullptr;
    const auto found = doc->second.find(node.id());
    return found != doc->second.end() ? found->second : nullptr;
}

void WidgetModelTree::indexTreeItem(QTreeWidgetItem* item)
{
    const DocumentTreeNode node = Internal::treeItemDocumentTreeNode(item);
    if (!node.isValid())
        return;
    m_nodeItems[node.document()->identifier()][node.id()] = item;
    // A parent may have been hidden while this row was still waiting for its
    // population slice. Initial check state follows the published scene and
    // must never be interpreted as a new user visibility command.
    if (m_guiApp && node.document()->isLoading() && (item->flags() & Qt::ItemIsUserCheckable)) {
        GuiDocument* guiDoc = m_guiApp->findGuiDocument(node.document());
        if (guiDoc && guiDoc->isModelPublished()) {
            this->connectTreeModelDataChanged(false);
            item->setCheckState(0, QtCoreUtils::toQtCheckState(guiDoc->nodeVisibleState(node.id())));
            this->connectTreeModelDataChanged(true);
        }
    }
    // A 3D selection can arrive before this budgeted tree row is constructed.
    if (m_guiApp && m_guiApp->selectionModel()->isSelected(ApplicationItem(node))) {
        const ApplicationItem selected(node);
        this->onApplicationItemSelectionModelChanged({ &selected, 1 }, {});
    }
}

void WidgetModelTree::indexTreeBranch(QTreeWidgetItem* item)
{
    if (!item)
        return;
    std::vector<QTreeWidgetItem*> pending{ item };
    while (!pending.empty()) {
        QTreeWidgetItem* current = pending.back();
        pending.pop_back();
        this->indexTreeItem(current);
        for (int i = 0; i < current->childCount(); ++i)
            pending.push_back(current->child(i));
    }
}

void WidgetModelTree::unindexTreeBranch(QTreeWidgetItem* item)
{
    if (!item)
        return;
    std::vector<QTreeWidgetItem*> pending{ item };
    while (!pending.empty()) {
        QTreeWidgetItem* current = pending.back();
        pending.pop_back();
        const DocumentTreeNode node = Internal::treeItemDocumentTreeNode(current);
        if (node.isValid()) {
            const auto doc = m_nodeItems.find(node.document()->identifier());
            if (doc != m_nodeItems.end())
                doc->second.erase(node.id());
        }
        for (int i = 0; i < current->childCount(); ++i)
            pending.push_back(current->child(i));
    }
}

WidgetModelTreeBuilder* WidgetModelTree::findSupportBuilder(const DocumentPtr& doc) const
{
    auto it = std::find_if(
        std::next(m_vecBuilder.cbegin()),
        m_vecBuilder.cend(),
        [=](const BuilderPtr& builder) { return builder->supportsDocument(doc); }
    );
    return it != m_vecBuilder.cend() ? it->get() : m_vecBuilder.front().get();
}

WidgetModelTreeBuilder* WidgetModelTree::findSupportBuilder(const DocumentTreeNode& node) const
{
    Expects(node.isValid());
    auto it = std::find_if(
        std::next(m_vecBuilder.cbegin()),
        m_vecBuilder.cend(),
        [=](const BuilderPtr& builder) { return builder->supportsDocumentTreeNode(node); }
    );
    return it != m_vecBuilder.cend() ? it->get() : m_vecBuilder.front().get();
}

void WidgetModelTree::onDocumentEntityAdded(const DocumentPtr& doc, TreeNodeId entityId)
{
    QTreeWidgetItem* treeDoc = this->findTreeItem(doc);
    if (treeDoc && doc->isLoading()) {
        auto builder = this->findSupportBuilder({ doc, entityId });
        auto step = builder->createTreeItemSteps({ doc, entityId }, treeDoc);
        if (step) {
            m_pendingPopulation.push_back({ doc->identifier(), entityId, std::move(step) });
            treeDoc->setExpanded(true);
            m_populationTimer->start();
            this->updateLoadingState();
            return;
        }
    }

    QTreeWidgetItem* treeDocEntity = this->loadDocumentEntity({ doc, entityId });
    if (treeDoc) {
        treeDoc->addChild(treeDocEntity);
        this->indexTreeBranch(treeDocEntity);
        treeDoc->setExpanded(true);
    }
}

void WidgetModelTree::onDocumentEntityAboutToBeDestroyed(const DocumentPtr& doc, TreeNodeId entityId)
{
    const auto docId = doc->identifier();
    m_pendingPopulation.erase(std::remove_if(m_pendingPopulation.begin(), m_pendingPopulation.end(),
        [=](const PendingPopulation& job) { return job.docId == docId && job.rootId == entityId; }),
        m_pendingPopulation.end());
    QTreeWidgetItem* treeItem = this->findTreeItem({ doc, entityId });
    this->unindexTreeBranch(treeItem);
    delete treeItem;
    this->updateLoadingState();
}

bool WidgetModelTree::hasPendingPopulation(Document::Identifier docId) const
{
    return std::any_of(m_pendingPopulation.begin(), m_pendingPopulation.end(),
        [=](const PendingPopulation& job) { return job.docId == docId; });
}

bool WidgetModelTree::hasPopulationFailed(Document::Identifier docId) const
{
    return m_populationErrors.find(docId) != m_populationErrors.end();
}

void WidgetModelTree::processPendingPopulation()
{
    QElapsedTimer elapsed;
    elapsed.start();
    size_t processed = 0;
    while (!m_pendingPopulation.empty() && processed < 128 && elapsed.nsecsElapsed() < 4000000) {
        PendingPopulation job = std::move(m_pendingPopulation.front());
        m_pendingPopulation.pop_front();
        try {
            if (!job.step())
                m_pendingPopulation.push_back(std::move(job));
        }
        catch (const Standard_Failure& error) {
            m_populationErrors[job.docId] = error.GetMessageString()
                    ? error.GetMessageString() : "Unable to populate the model hierarchy";
        }
        catch (const std::exception& error) {
            m_populationErrors[job.docId] = error.what();
        }
        if (this->hasPopulationFailed(job.docId)) {
            AppModule::get()->emitError(m_populationErrors.at(job.docId));
            const auto docId = job.docId;
            m_pendingPopulation.erase(std::remove_if(m_pendingPopulation.begin(), m_pendingPopulation.end(),
                [=](const PendingPopulation& pending) { return pending.docId == docId; }), m_pendingPopulation.end());
        }
        ++processed;
    }
    if (m_pendingPopulation.empty())
        m_populationTimer->stop();
    this->updateLoadingState();
}

void WidgetModelTree::onTreeWidgetDocumentSelectionChanged(
        const QItemSelection& selected, const QItemSelection& deselected
    )
{
    const QModelIndexList listSelectedIndex = selected.indexes();
    const QModelIndexList listDeselectedIndex = deselected.indexes();
    std::vector<ApplicationItem> vecSelected;
    std::vector<ApplicationItem> vecDeselected;
    vecSelected.reserve(listSelectedIndex.size());
    vecDeselected.reserve(listDeselectedIndex.size());
    for (const QModelIndex& index : listSelectedIndex) {
        const QTreeWidgetItem* treeItem = m_ui->treeWidget_Model->itemFromIndex(index);
        const ApplicationItem item = Internal::toApplicationItem(treeItem);
        if (item.isValid() && this->canInteractWithDocument(item.document()))
            vecSelected.push_back(item);
    }

    for (const QModelIndex& index : listDeselectedIndex) {
        const QTreeWidgetItem* treeItem = m_ui->treeWidget_Model->itemFromIndex(index);
        vecDeselected.push_back(Internal::toApplicationItem(treeItem));
    }

    for (const ApplicationItem& item : m_guiApp->selectionModel()->selectedItems()) {
        if (std::find(vecDeselected.begin(), vecDeselected.end(), item) == vecDeselected.end())
            vecSelected.push_back(item);
    }
    m_guiApp->selectionModel()->replace(vecSelected);
}

void WidgetModelTree::onApplicationItemSelectionModelChanged(
        gsl::span<const ApplicationItem> selected, gsl::span<const ApplicationItem> deselected
    )
{
    QElapsedTimer elapsed;
    elapsed.start();
    const QSignalBlocker selectionBlocker(m_ui->treeWidget_Model->selectionModel());
    std::size_t matched = 0;
    QTreeWidgetItem* reveal = nullptr;
    std::vector<QTreeWidgetItem*> updatedRows;
    ApplicationItem traceItem;
    const auto markUpdated = [&](QTreeWidgetItem* item) {
        if (std::find(updatedRows.begin(), updatedRows.end(), item) == updatedRows.end())
            updatedRows.push_back(item);
    };

    auto fnSetSelected = [&](gsl::span<const ApplicationItem> spanAppItem, bool on) {
        for (const ApplicationItem& appItem : spanAppItem) {
            if (!appItem.isValid())
                continue;

            if (!traceItem.isValid())
                traceItem = appItem;
            QTreeWidgetItem* treeItem = appItem.isDocumentTreeNode()
                    ? this->findTreeItem(appItem.documentTreeNode()) : this->findTreeItem(appItem.document());
            if (!treeItem)
                continue;

            if (treeItem->isSelected() != on)
                markUpdated(treeItem);
            treeItem->setSelected(on);
            ++matched;
            if (on && !reveal) {
                reveal = treeItem;
                traceItem = appItem;
            }
        }
    };

    fnSetSelected(deselected, false);
    fnSetSelected(selected, true);
    if (reveal) {
        for (QTreeWidgetItem* parent = reveal->parent(); parent; parent = parent->parent()) {
            if (!parent->isExpanded())
                markUpdated(parent);
            parent->setExpanded(true);
        }
        if (m_ui->treeWidget_Model->currentItem() != reveal)
            markUpdated(reveal);
        m_ui->treeWidget_Model->setCurrentItem(reveal, 0, QItemSelectionModel::NoUpdate);
        m_ui->treeWidget_Model->scrollToItem(reveal, QAbstractItemView::PositionAtCenter);
    }
    ++m_selectionSyncStats.events;
    m_selectionSyncStats.matchedItems = matched;
    m_selectionSyncStats.lastMs = elapsed.nsecsElapsed() / 1.e6;
    m_selectionSyncStats.maxMs = std::max(m_selectionSyncStats.maxMs, m_selectionSyncStats.lastMs);
    InteractionTrace::treeSynchronized(
        InteractionTrace::currentToken(), m_ui->treeWidget_Model->viewport(),
        traceItem.isValid() ? traceItem.document()->identifier() : -1,
        traceItem.isDocumentTreeNode() ? traceItem.documentTreeNode().id() : 0,
        reveal != nullptr, int(updatedRows.size()));
}

void WidgetModelTree::connectTreeModelDataChanged(bool on)
{
    if (on) {
        m_connTreeModelDataChanged = QObject::connect(
            m_ui->treeWidget_Model->model(), &QAbstractItemModel::dataChanged,
            this, &WidgetModelTree::onTreeModelDataChanged, Qt::UniqueConnection
        );
    }
    else {
        QObject::disconnect(m_connTreeModelDataChanged);
    }
}

void WidgetModelTree::connectTreeWidgetDocumentSelectionChanged(bool on)
{
    if (on) {
        m_connTreeWidgetDocumentSelectionChanged = QObject::connect(
            m_ui->treeWidget_Model->selectionModel(), &QItemSelectionModel::selectionChanged,
            this, &WidgetModelTree::onTreeWidgetDocumentSelectionChanged,
            Qt::UniqueConnection
        );
    }
    else {
        QObject::disconnect(m_connTreeWidgetDocumentSelectionChanged);
    }
}

void WidgetModelTree::onTreeModelDataChanged(
        const QModelIndex& topLeft, const QModelIndex& bottomRight, const QVector<int>& roles
    )
{
    if (roles.contains(Qt::CheckStateRole) && topLeft == bottomRight) {
        const QModelIndex& indexItem = topLeft;
        const auto qtCheckState = Qt::CheckState(indexItem.data(Qt::CheckStateRole).toInt());
        const auto checkState = QtCoreUtils::toCheckState(qtCheckState);
        if (checkState == CheckState::Partially)
            return;

        const QVariant var = indexItem.data(Internal::TreeItemDocumentTreeNodeRole);
        auto treeNode = var.isValid() ? var.value<DocumentTreeNode>() : DocumentTreeNode::null();
        if (!treeNode.isValid())
            return;

        if (!this->canInteractWithDocument(treeNode.document()))
            return;

        GuiDocument* guiDoc = m_guiApp->findGuiDocument(treeNode.document());
        if (!guiDoc)
            return;

        guiDoc->setNodeVisible(treeNode.id(), checkState == CheckState::On ? true : false);
        guiDoc->graphicsScene()->redraw();
    }
}

void WidgetModelTree::onNodesVisibilityChanged(
        const GuiDocument* guiDoc, const std::unordered_map<TreeNodeId, CheckState>& mapNodeId
    )
{
    this->connectTreeModelDataChanged(false);
    auto _ = gsl::finally([=]{ this->connectTreeModelDataChanged(true); });

    for (const auto& entry : mapNodeId) {
        if (QTreeWidgetItem* item = this->findTreeItem({ guiDoc->document(), entry.first }))
            item->setCheckState(0, QtCoreUtils::toQtCheckState(entry.second));
    }
}

} // namespace Mayo
