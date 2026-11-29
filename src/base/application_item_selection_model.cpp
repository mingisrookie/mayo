/****************************************************************************
** Copyright (c) 2016, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#include "application_item_selection_model.h"

namespace Mayo {

namespace {

static bool hasApplicationItem(gsl::span<const ApplicationItem> vec, const ApplicationItem& item)
{
    auto itFound = std::find(vec.begin(), vec.end(), item);
    return itFound != vec.end();
}

static std::vector<ApplicationItem>::iterator findApplicationItem(
        std::vector<ApplicationItem>& vec, const ApplicationItem& item)
{
    return std::find(vec.begin(), vec.end(), item);
}

} // namespace

gsl::span<const ApplicationItem> ApplicationItemSelectionModel::selectedItems() const
{
    return m_vecSelectedItem;
}

bool ApplicationItemSelectionModel::isSelected(const ApplicationItem& item)
{
    return hasApplicationItem(m_vecSelectedItem, item);
}

void ApplicationItemSelectionModel::add(const ApplicationItem& item)
{
    if (!hasApplicationItem(m_vecSelectedItem, item)) {
        m_vecSelectedItem.push_back(item);
        std::vector<ApplicationItem> vecItem = { item };
        this->signalChanged.send(vecItem, {});
    }
}

void ApplicationItemSelectionModel::add(gsl::span<const ApplicationItem> vecItem)
{
    std::vector<ApplicationItem> signalVecItem;
    for (const ApplicationItem& item : vecItem) {
        if (!hasApplicationItem(m_vecSelectedItem, item)) {
            m_vecSelectedItem.push_back(item);
            signalVecItem.push_back(item);
        }
    }

    if (!signalVecItem.empty())
        this->signalChanged.send(signalVecItem, {});
}

void ApplicationItemSelectionModel::remove(const ApplicationItem& item)
{
    auto itFound = findApplicationItem(m_vecSelectedItem, item);
    if (itFound != m_vecSelectedItem.end()) {
        m_vecSelectedItem.erase(itFound);
        std::vector<ApplicationItem> vecItem = { item };
        this->signalChanged.send({}, vecItem);
    }
}

void ApplicationItemSelectionModel::remove(gsl::span<const ApplicationItem> vecItem)
{
    std::vector<ApplicationItem> signalVecItem;
    for (const ApplicationItem& item : vecItem) {
        auto itFound = findApplicationItem(m_vecSelectedItem, item);
        if (itFound != m_vecSelectedItem.end()) {
            m_vecSelectedItem.erase(itFound);
            signalVecItem.push_back(item);
        }
    }

    if (!signalVecItem.empty())
        this->signalChanged.send({}, signalVecItem);
}

void ApplicationItemSelectionModel::clear()
{
    if (!m_vecSelectedItem.empty()) {
        // Warning: slots connected to changed() signal may indirectly access m_vecSelectedItem
        const auto vecDeselectedItem = m_vecSelectedItem;
        m_vecSelectedItem.clear();
        this->signalChanged.send({}, vecDeselectedItem);
    }
}

void ApplicationItemSelectionModel::replace(gsl::span<const ApplicationItem> vecItem)
{
    // Build the new state before touching the current vector: callers may pass
    // selectedItems() itself, and slots must observe the complete replacement.
    std::vector<ApplicationItem> replacement;
    std::vector<ApplicationItem> added;
    std::vector<ApplicationItem> removed;
    replacement.reserve(vecItem.size());
    for (const ApplicationItem& item : vecItem) {
        if (!hasApplicationItem(replacement, item)) {
            replacement.push_back(item);
            if (!hasApplicationItem(m_vecSelectedItem, item))
                added.push_back(item);
        }
    }
    for (const ApplicationItem& item : m_vecSelectedItem) {
        if (!hasApplicationItem(replacement, item))
            removed.push_back(item);
    }
    if (added.empty() && removed.empty())
        return;

    m_vecSelectedItem = std::move(replacement);
    this->signalChanged.send(added, removed);
}

} // namespace Mayo
