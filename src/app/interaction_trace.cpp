/****************************************************************************
** Copyright (c) 2026, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#include "interaction_trace.h"
#include "../base/occt_ncollection_indexed_datamap_of_stringstring.h"

#include <Graphic3d_DiagnosticInfo.hxx>
#include <V3d_View.hxx>

#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QEvent>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QHash>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QMap>
#include <QtCore/QPointer>
#include <QtCore/QSet>
#include <QtCore/QThread>
#include <QtCore/QTimer>
#include <QtCore/QVector>
#include <QtWidgets/QWidget>

#include <utility>

namespace Mayo {
namespace {

using Token = InteractionTrace::Token;

const QString& tracePath()
{
    // Configuration is fixed before process startup, keeping the disabled path
    // to one cached empty check for every input event.
    static const QString path = qEnvironmentVariable("MAYO_INTERACTION_TRACE_FILE");
    return path;
}

class TraceState : public QObject {
public:
    struct View {
        int documentId = -1;
        std::function<bool()> isLoading;
        quint64 redrawCount = 0;
        QJsonObject lastRedraw;
    };

    struct Input {
        QPointer<QWidget> viewport;
        QString action;
        int documentId = -1;
        bool loading = false;
        double inputMs = 0.;
        int viewportWidth = 0;
        int viewportHeight = 0;
        double devicePixelRatio = 1.;
        bool frameComplete = false;
        bool treePaintComplete = false;
        bool treeRequested = false;
        bool treeMatched = false;
        int updatedRows = 0;
        std::uint64_t nodeId = 0;
    };

    explicit TraceState(QObject* parent)
        : QObject(parent), m_file(tracePath())
    {
        m_clock.start();
        QDir().mkpath(QFileInfo(m_file.fileName()).absolutePath());
        if (!m_file.open(QIODevice::WriteOnly | QIODevice::Text)) {
            qWarning("Cannot create Mayo interaction trace: %s", qPrintable(m_file.fileName()));
            return;
        }

        QJsonObject header;
        header["schema"] = 1;
        header["event"] = "trace_started";
        header["time_utc"] = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
        header["process_id"] = double(QCoreApplication::applicationPid());
        header["clock"] = "monotonic milliseconds since trace startup";
        header["input_boundary"] = "Qt input handler dispatch, excluding OS input delivery";
        header["frame_boundary"] = "OCCT redraw completed, excluding physical display presentation";
        header["redraw_boundary"] = "Explicit widget redraw, including camera-dependent HLR update when needed; excludes Qt paint wait and physical display presentation";
        header["tree_paint_boundary"] = "queued callback after Qt viewport Paint handling, excluding physical display presentation";
        this->write(header);
    }

    bool writable() const { return m_file.isOpen(); }

    void registerView(QWidget* viewport, int documentId, std::function<bool()> isLoading)
    {
        if (!viewport || !this->writable())
            return;
        const bool inserted = !m_views.contains(viewport);
        m_views.insert(viewport, { documentId, std::move(isLoading) });
        if (inserted) {
            QObject::connect(viewport, &QObject::destroyed, this, [this, viewport] {
                m_views.remove(viewport);
                for (auto it = m_inputs.begin(); it != m_inputs.end();) {
                    if (it->viewport.isNull() || it->viewport.data() == viewport)
                        it = m_inputs.erase(it);
                    else
                        ++it;
                }
            });
        }
    }

    Token begin(const char* action, QWidget* viewport)
    {
        const auto view = m_views.constFind(viewport);
        if (!this->writable() || view == m_views.cend() || !action || !*action)
            return 0;

        // Retain completed inputs for synchronous callbacks which may run after
        // a redraw, while bounding retained state during hidden/blocked views.
        constexpr int retainedInputLimit = 2048;
        if (m_inputs.size() >= retainedInputLimit) {
            const auto oldest = m_inputs.begin();
            if (!oldest->frameComplete) {
                QJsonObject dropped = this->event(oldest.key(), oldest.value(), "frame_not_observed");
                dropped["reason"] = "bounded trace retention reached before a matching frame";
                this->write(dropped);
            }
            m_inputs.erase(oldest);
        }

        Input input;
        input.viewport = viewport;
        input.action = QString::fromLatin1(action);
        input.documentId = view->documentId;
        input.loading = view->isLoading && view->isLoading();
        input.inputMs = this->now();
        input.viewportWidth = viewport->width();
        input.viewportHeight = viewport->height();
        input.devicePixelRatio = viewport->devicePixelRatioF();
        const Token token = ++m_nextToken;
        m_inputs.insert(token, input);
        return token;
    }

    void handled(Token token)
    {
        const auto input = m_inputs.constFind(token);
        if (input != m_inputs.cend())
            this->write(this->event(token, input.value(), "input_handled"));
    }

    void setAction(const char* action)
    {
        auto input = m_inputs.find(current);
        if (input != m_inputs.end() && action && *action)
            input->action = QString::fromLatin1(action);
    }

    void frameRendered(QWidget* viewport)
    {
        const double completedMs = this->now();
        const auto view = m_views.constFind(viewport);
        for (auto it = m_inputs.begin(); it != m_inputs.end(); ++it) {
            if (it->viewport.data() != viewport || it->frameComplete)
                continue;
            it->frameComplete = true;
            QJsonObject event = this->event(it.key(), it.value(), "frame_rendered", completedMs);
            if (view != m_views.cend()) {
                for (auto metric = view->lastRedraw.begin(); metric != view->lastRedraw.end(); ++metric)
                    event[metric.key()] = metric.value();
            }
            this->write(event);
        }
    }

    void redrawCompleted(QWidget* viewport, const V3d_View& occView,
                         const char* backend, double elapsedMs)
    {
        auto view = m_views.find(viewport);
        if (view == m_views.end())
            return;
        QJsonObject metrics;
        metrics["redraw_index"] = double(++view->redrawCount);
        metrics["redraw_ms"] = elapsedMs;
        metrics["view_backend"] = QString::fromLatin1(backend);
        metrics["computed_mode"] = bool(occView.ComputedMode());
        metrics["msaa_samples"] = occView.RenderingParams().NbMsaaSamples;
        metrics["resolution_scale"] = double(occView.RenderingParams().RenderResolutionScale);
        metrics["displayed_structures"] = occView.View()->NumberOfDisplayedStructures();
        view->lastRedraw = metrics;

        QJsonObject event = metrics;
        event["event"] = "redraw_completed";
        event["document_id"] = view->documentId;
        event["phase"] = view->isLoading && view->isLoading() ? "loading" : "ready";
        event["completed_ms"] = this->now();
        if (view->redrawCount == 1) {
            // Record the renderer used by the real view once, so a software
            // renderer or unusual driver need not be guessed from frame times.
            NCollection_IndexedDataMapOfStringString diagnostics;
            occView.DiagnosticInformation(diagnostics, Graphic3d_DiagnosticInfo_Device);
            QJsonObject device;
            for (int i = 1; i <= diagnostics.Extent(); ++i)
                device[QString::fromLatin1(diagnostics.FindKey(i).ToCString())] =
                        QString::fromLatin1(diagnostics.FindFromIndex(i).ToCString());
            event["graphics_device"] = device;
        }
        this->write(event);
    }

    void treeSynchronized(Token token, QWidget* viewport, int documentId,
                          std::uint64_t nodeId, bool matched, int updatedRows)
    {
        auto input = m_inputs.find(token);
        if (input == m_inputs.end() || input->documentId != documentId)
            return;
        input->treeMatched = matched;
        input->treeRequested = true;
        input->updatedRows = updatedRows;
        input->nodeId = nodeId;
        this->write(this->event(token, input.value(), "tree_synchronized"));
        if (!viewport || !matched)
            return;
        if (updatedRows <= 0) {
            this->write(this->event(token, input.value(), "tree_paint_not_required"));
            return;
        }

        if (!m_treeViewports.contains(viewport)) {
            m_treeViewports.insert(viewport);
            viewport->installEventFilter(this);
            QObject::connect(viewport, &QObject::destroyed, this, [this, viewport] {
                m_treeViewports.remove(viewport);
                m_pendingTreePaint.remove(viewport);
            });
        }
        m_pendingTreePaint[viewport].append(token);
    }

    Token current = 0;

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (event->type() != QEvent::Paint || !m_pendingTreePaint.contains(watched))
            return false;
        const QVector<Token> tokens = m_pendingTreePaint.take(watched);
        // An event filter runs before QWidget::paintEvent. Report from a queued
        // callback so the paint handler has returned; never call this "paint"
        // completion at the filter's pre-dispatch entry point.
        QTimer::singleShot(0, this, [this, tokens] {
            const double completedMs = this->now();
            for (Token token : tokens) {
                auto input = m_inputs.find(token);
                if (input == m_inputs.end() || input->treePaintComplete)
                    continue;
                input->treePaintComplete = true;
                this->write(this->event(token, input.value(), "tree_paint_processed", completedMs));
            }
        });
        return false;
    }

private:
    double now() const { return double(m_clock.nsecsElapsed()) / 1000000.; }

    QJsonObject event(Token token, const Input& input, const char* name, double completedMs = -1.) const
    {
        if (completedMs < 0.)
            completedMs = this->now();
        QJsonObject event;
        event["event"] = QString::fromLatin1(name);
        event["seq"] = double(token);
        event["action"] = input.action;
        event["phase"] = input.loading ? "loading" : "ready";
        event["document_id"] = input.documentId;
        event["viewport_width"] = input.viewportWidth;
        event["viewport_height"] = input.viewportHeight;
        event["device_pixel_ratio"] = input.devicePixelRatio;
        event["input_ms"] = input.inputMs;
        event["completed_ms"] = completedMs;
        event["latency_ms"] = completedMs - input.inputMs;
        if (input.treeRequested) {
            event["node_id"] = QString::number(qulonglong(input.nodeId));
            event["matched"] = input.treeMatched;
            event["updated_rows"] = input.updatedRows;
        }
        return event;
    }

    void write(const QJsonObject& event)
    {
        if (!m_file.isOpen())
            return;
        const QByteArray line = QJsonDocument(event).toJson(QJsonDocument::Compact) + '\n';
        if (m_file.write(line) != line.size() || !m_file.flush()) {
            qWarning("Cannot write Mayo interaction trace: %s", qPrintable(m_file.fileName()));
            m_file.close();
        }
    }

    QFile m_file;
    QElapsedTimer m_clock;
    QHash<QWidget*, View> m_views;
    QMap<Token, Input> m_inputs;
    QSet<QObject*> m_treeViewports;
    QHash<QObject*, QVector<Token>> m_pendingTreePaint;
    Token m_nextToken = 0;
};

TraceState* state(bool create = true)
{
    static QPointer<TraceState> instance;
    if (tracePath().isEmpty())
        return nullptr;
    if (auto app = QCoreApplication::instance()) {
        if (QThread::currentThread() != app->thread())
            return nullptr;
        if (!instance && create)
            instance = new TraceState(app);
    }
    return instance.data();
}

} // namespace

bool InteractionTrace::isEnabled()
{
    return !tracePath().isEmpty();
}

void InteractionTrace::registerView(QWidget* viewport, int documentId, std::function<bool()> isLoading)
{
    if (auto trace = state())
        trace->registerView(viewport, documentId, std::move(isLoading));
}

InteractionTrace::InputScope::InputScope(const char* action, QWidget* viewport)
{
    if (auto trace = state()) {
        m_previous = trace->current;
        m_token = trace->begin(action, viewport);
        trace->current = m_token;
    }
}

InteractionTrace::InputScope::~InputScope()
{
    if (m_token || m_previous) {
        if (auto trace = state(false)) {
            if (m_token)
                trace->handled(m_token);
            trace->current = m_previous;
        }
    }
}

InteractionTrace::Token InteractionTrace::currentToken()
{
    const auto trace = state(false);
    return trace ? trace->current : 0;
}

void InteractionTrace::setCurrentAction(const char* action)
{
    if (auto trace = state(false))
        trace->setAction(action);
}

void InteractionTrace::frameRendered(QWidget* viewport)
{
    if (auto trace = state(false))
        trace->frameRendered(viewport);
}

void InteractionTrace::redrawCompleted(QWidget* viewport, const V3d_View& view,
                                      const char* backend, double elapsedMs)
{
    if (auto trace = state(false))
        trace->redrawCompleted(viewport, view, backend, elapsedMs);
}

void InteractionTrace::treeSynchronized(Token token, QWidget* treeViewport, int documentId,
                                      std::uint64_t nodeId, bool matched, int updatedRows)
{
    if (token) {
        if (auto trace = state(false))
            trace->treeSynchronized(token, treeViewport, documentId, nodeId, matched, updatedRows);
    }
}

} // namespace Mayo
