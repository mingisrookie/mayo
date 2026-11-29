/****************************************************************************
** Copyright (c) 2026, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#pragma once

#include <QtCore/QtGlobal>
#include <cstdint>
#include <functional>

class QWidget;
class V3d_View;

namespace Mayo {

// Optional, UI-thread-only measurement of real input handling. Enable before
// starting Mayo with MAYO_INTERACTION_TRACE_FILE=<local JSONL path>. Unset leaves
// normal input handling without logging, timers or additional event filters.
class InteractionTrace {
public:
    using Token = quint64;

    static bool isEnabled();
    static void registerView(QWidget* viewport, int documentId, std::function<bool()> isLoading);

    // Wrap the actual Qt event dispatch, not a queued estimate of its lifetime.
    // Synchronous 3D selection/tree callbacks can obtain the matching token.
    class InputScope {
    public:
        InputScope(const char* action, QWidget* viewport);
        ~InputScope();
        InputScope(const InputScope&) = delete;
        InputScope& operator=(const InputScope&) = delete;
        Token token() const { return m_token; }

    private:
        Token m_token = 0;
        Token m_previous = 0;
    };

    static Token currentToken();
    static void setCurrentAction(const char* action);
    // Measures the explicit widget render separately from time waiting for Qt
    // to deliver a paint. Does not enable extra OCCT counters or change quality.
    static void redrawCompleted(QWidget* viewport, const V3d_View& view,
                                const char* backend, double elapsedMs);
    // Call only from IWidgetOccView::signalFrameRendered (OCCT redraw completed).
    static void frameRendered(QWidget* viewport);

    // The first endpoint is logical tree synchronization. The optional second
    // endpoint is a queued callback after the tree viewport's Qt Paint event.
    // Neither endpoint claims physical display presentation or OS input latency.
    static void treeSynchronized(Token token, QWidget* treeViewport, int documentId,
                                 std::uint64_t nodeId, bool matched, int updatedRows);
};

} // namespace Mayo
