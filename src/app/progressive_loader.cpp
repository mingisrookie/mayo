/****************************************************************************
** Copyright (c) 2026, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#include "progressive_loader.h"

#include "app_module.h"
#include "app_module_properties.h"
#include "commands_api.h"
#include "preview_cache.h"
#include "preview_mesh_pipeline.h"
#include "progressive_mesh.h"
#include "widget_gui_document.h"
#include "widget_occ_view.h"
#include "widget_model_tree.h"
#include "../base/application.h"
#include "../base/document.h"
#include "../base/io_parameters_provider.h"
#include "../base/io_system.h"
#include "../base/property_value_conversion.h"
#include "../base/task_manager.h"
#include "../base/task_progress.h"
#include "../gui/gui_application.h"
#include "../gui/gui_document.h"
#include "../qtcommon/filepath_conv.h"

#include <common/mayo_version.h>
#include <Standard_Version.hxx>
#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDataStream>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QPointer>
#include <QtCore/QSaveFile>
#include <QtCore/QStandardPaths>
#include <QtCore/QTimer>
#include <QtWidgets/QLabel>
#include <QtWidgets/QWidget>

#include <array>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <type_traits>

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif

namespace Mayo {
namespace {

using Clock = std::chrono::steady_clock;
using PreviewPtr = std::shared_ptr<const MeshPreview>;

double elapsedMs(Clock::time_point from)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - from).count();
}

bool environmentOff(const char* name)
{
    return qEnvironmentVariableIsSet(name) && qEnvironmentVariableIntValue(name) == 0;
}

std::size_t previewWorkerCount()
{
    bool specified = false;
    const int requested = qEnvironmentVariableIntValue("MAYO_PREVIEW_WORKERS", &specified);
    if (specified)
        return std::size_t(std::clamp(requested, 0, 8));
    const unsigned cores = std::thread::hardware_concurrency();
    // Leave one core for STEP conversion/UI and bound detached BRep memory.
    return cores == 1 ? 0 : std::min(4u, cores > 1 ? cores - 1 : 2u);
}

double processCpuTimeMs()
{
#ifdef _WIN32
    FILETIME created{}, exited{}, kernel{}, user{};
    if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
        const auto ticks = [](FILETIME value) {
            return (std::uint64_t(value.dwHighDateTime) << 32) | value.dwLowDateTime;
        };
        return double(ticks(kernel) + ticks(user)) / 10000.;
    }
#else
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) == 0)
        return 1000. * (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec)
                + (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1000.;
#endif
    return 0.;
}

QString loadingTr(const char* source)
{
    return QCoreApplication::translate("Mayo::ProgressiveLoader", source);
}

QString loadingReportPath()
{
    QString path = qEnvironmentVariable("MAYO_LOADING_REPORT");
    if (path.isEmpty()) {
        path = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)
                + "/loading-reports/latest-loading.json";
    }
    return QFileInfo(path).absoluteFilePath();
}

// Import warnings are normally collected until conversion returns. These
// diagnostic events instead reach disk synchronously before entering the
// fallback, so a still-loading or interrupted large file leaves useful evidence.
class LoadingDiagnostics {
public:
    LoadingDiagnostics(const QString& path, const FilePath& source, Clock::time_point start)
        : m_file(path), m_start(start)
    {
        QDir().mkpath(QFileInfo(path).absolutePath());
        if (!m_file.open(QIODevice::WriteOnly | QIODevice::Text)) {
            AppModule::get()->emitWarning("Could not create loading diagnostic log: " + path.toStdString());
            return;
        }
        QJsonObject event;
        event["event"] = "load_started";
        event["file"] = filepathTo<QString>(source);
        this->write(std::move(event));
    }

    void emitMessage(MessageType type, std::string_view message)
    {
        QJsonObject event;
        event["event"] = "transfer_diagnostic";
        event["type"] = type == MessageType::Warning ? "warning" : "info";
        event["message"] = QString::fromUtf8(message.data(), int(message.size()));
        this->write(std::move(event));
        AppModule::get()->emitMessage(type, message);
    }

private:
    void write(QJsonObject event)
    {
        if (!m_file.isOpen())
            return;
        event["elapsed_ms"] = elapsedMs(m_start);
        event["time_utc"] = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
        const QByteArray bytes = QJsonDocument(event).toJson(QJsonDocument::Compact) + '\n';
        if (m_file.write(bytes) != bytes.size() || !m_file.flush()) {
            const QString path = m_file.fileName();
            m_file.close();
            AppModule::get()->emitWarning("Could not write loading diagnostic log: " + path.toStdString());
        }
    }

    QFile m_file;
    Clock::time_point m_start;
};

// The registry is UI-thread only. No worker ever looks up a document in Application
// or a task in TaskManager, whose maps are also UI-thread affine.
int activeLoadCount = 0;
bool anyLoadFailed = false;

struct FrozenParameters : IO::ParametersProvider {
    IO::Format format = IO::Format_Unknown;
    std::unique_ptr<PropertyGroup> reader;
    const PropertyGroup* findReaderParameters(IO::Format f) const override {
        return f == format ? reader.get() : nullptr;
    }
    const PropertyGroup* findWriterParameters(IO::Format) const override { return nullptr; }
};

QByteArray parameterFingerprint(
        const FrozenParameters& params, const BRepMeshingOptions& meshing, bool expandCompounds)
{
    QByteArray bytes;
    QDataStream out(&bytes, QIODevice::WriteOnly);
    out.setVersion(QDataStream::Qt_5_12);
    out << QStringLiteral("Mayo-progressive-preview-1") << QStringLiteral(OCC_VERSION_COMPLETE)
        << QString::fromUtf8(strVersion) << QString::fromUtf8(strVersionCommitId)
        << qint32(params.format) << qint32(meshing.quality) << expandCompounds;
    out << meshing.customChordalDeflection.value() << meshing.customAngularDeflection.value()
        << meshing.customRelative;
    for (auto quality : { BRepMeshingOptions::Quality::VeryCoarse, BRepMeshingOptions::Quality::Coarse,
                         BRepMeshingOptions::Quality::Normal, BRepMeshingOptions::Quality::Precise,
                         BRepMeshingOptions::Quality::VeryPrecise }) {
        const auto& coeff = meshing.coefficients(quality);
        out << coeff.chordalDeflection << coeff.angularDeflection;
    }
    PropertyValueConversion conversion;
    if (params.reader) {
        for (const Property* prop : params.reader->properties()) {
            const auto name = prop->name().key;
            out << QString::fromUtf8(name.data(), int(name.size()));
            const auto variant = conversion.toVariant(*prop);
            out << quint32(variant.index());
            std::visit([&out](const auto& value) {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, bool> || std::is_same_v<T, double>) out << value;
                else if constexpr (std::is_same_v<T, int>) out << qint32(value);
                else if constexpr (std::is_same_v<T, std::string>) out << QByteArray(value.data(), int(value.size()));
                else if constexpr (std::is_same_v<T, std::vector<uint8_t>>)
                    out << QByteArray(reinterpret_cast<const char*>(value.data()), int(value.size()));
            }, variant.asBaseVariant());
        }
    }
    return bytes;
}

// A complete content digest is necessary: same-name, same-size STEP revisions
// must never reuse an earlier preview. External-document markers conservatively
// disable cache admission even if a reader failed to resolve such a reference.
QString sourceFingerprint(const FilePath& path, const QByteArray& parameters,
                          const std::function<bool()>& canceled)
{
    QFile file(filepathTo<QString>(path));
    if (!file.open(QIODevice::ReadOnly))
        return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(parameters);
    QByteArray tail;
    while (!file.atEnd()) {
        if (canceled())
            return {};
        const QByteArray chunk = file.read(1024 * 1024);
        if (chunk.isEmpty() && file.error() != QFileDevice::NoError)
            return {};
        const QByteArray scan = (tail + chunk).toUpper();
        if (scan.contains("DOCUMENT_FILE") || scan.contains("EXTERNAL_SOURCE")
                || scan.contains("EXTERNALLY_DEFINED"))
            return {};
        tail = chunk.right(64);
        hash.addData(chunk);
    }
    return QString::fromLatin1(hash.result().toHex());
}

struct LoadingSession {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<PreviewPtr> previews;
    std::size_t queuedBytes = 0;
    std::size_t peakQueuedBytes = 0;
    std::atomic<bool> canceled{false};
    // Source-document ownership ends before optional detached-cache I/O. The
    // UI may publish the document after this release/acquire handoff while the
    // same worker finishes serializing its independent mesh snapshots.
    std::atomic<bool> documentReady{false};
    std::atomic<bool> workerDone{false};
    std::atomic<std::size_t> geometryTotal{0};
    std::atomic<std::size_t> geometryCompleted{0};
    std::atomic<double> geometryCompleteMs{-1.};
    std::atomic<std::size_t> meshJobsBeforeGeometryComplete{0};
    bool firstFrameRendered = false; // Protected by mutex, acknowledged by the UI.
    bool success = false;
    bool cacheHit = false;
    bool cacheSaved = false;
    NCollection_Sequence<TDF_Label> entities;
    Bnd_Box bounds;
    bool boundsReady = false;
    std::array<double, 4> stageMs{};
    double sourceHashMs = 0.;
    double cacheReadMs = 0.;
    double cacheWriteMs = 0.;
    double queueWaitMs = 0.;
    double firstFrameWaitMs = 0.;
    double conversionPreviewMs = 0.;
    double finalMeshMs = 0.;
    double cacheSnapshotMs = 0.;
    PreviewMeshPipeline::Statistics meshStatistics;
    double cpuStartMs = processCpuTimeMs();
    double documentReadyMs = -1.;
    double workerMs = 0.;
    std::size_t products = 0;
    std::size_t triangles = 0;
    std::size_t instances = 0;
    Clock::time_point start = Clock::now();

    void cancel() {
        canceled = true;
        changed.notify_all();
    }

    bool enqueue(PreviewPtr preview, TaskProgress* progress,
                 const PreviewMeshPipeline::IsCanceled& otherCanceled = {}) {
        std::unique_lock<std::mutex> lock(mutex);
        const auto shouldCancel = [&] {
            return canceled || TaskProgress::isAbortRequested(progress)
                    || (otherCanceled && otherCanceled());
        };
        constexpr std::size_t byteLimit = 32 * 1024 * 1024;
        // One oversized product is allowed on an otherwise empty queue so a
        // complex single part cannot deadlock waiting for impossible capacity.
        while (!previews.empty() && (previews.size() >= 64
                || queuedBytes + preview->estimatedBytes > byteLimit)) {
            if (shouldCancel())
                return false;
            const auto waitStart = Clock::now();
            changed.wait_for(lock, std::chrono::milliseconds(20));
            queueWaitMs += elapsedMs(waitStart);
        }
        if (shouldCancel())
            return false;
        queuedBytes += preview->estimatedBytes;
        peakQueuedBytes = std::max(peakQueuedBytes, queuedBytes);
        previews.push_back(std::move(preview));
        return true;
    }

    void acknowledgeFirstFrame() {
        std::lock_guard<std::mutex> lock(mutex);
        firstFrameRendered = true;
        changed.notify_all();
    }

    bool awaitFirstFrame(TaskProgress* progress) {
        std::unique_lock<std::mutex> lock(mutex);
        const auto waitStart = Clock::now();
        // Startup backpressure gives the first completed product to the display
        // before continuing conversion. This waits for a real paint, not a timer
        // delay; minimized/unexposed views have a bounded fallback. Cancellation
        // wakes the producer immediately. Later products use normal queue limits.
        const auto deadline = waitStart + std::chrono::seconds(1);
        while (!firstFrameRendered && !canceled && !TaskProgress::isAbortRequested(progress)
                && Clock::now() < deadline)
            changed.wait_for(lock, std::chrono::milliseconds(20));
        firstFrameWaitMs += elapsedMs(waitStart);
        return !canceled && !TaskProgress::isAbortRequested(progress);
    }

    PreviewPtr takePreview() {
        std::lock_guard<std::mutex> lock(mutex);
        if (previews.empty())
            return {};
        PreviewPtr result = std::move(previews.front());
        previews.pop_front();
        queuedBytes -= result->estimatedBytes;
        changed.notify_all();
        return result;
    }

    bool hasQueuedPreviews() {
        std::lock_guard<std::mutex> lock(mutex);
        return !previews.empty();
    }

    void discardPreviews() {
        std::lock_guard<std::mutex> lock(mutex);
        previews.clear();
        queuedBytes = 0;
        changed.notify_all();
    }
};

std::uint64_t processPeakMemory()
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS counters{};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
        return counters.PeakWorkingSetSize;
#else
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) == 0) {
#ifdef __APPLE__
        return usage.ru_maxrss;
#else
        return std::uint64_t(usage.ru_maxrss) * 1024;
#endif
    }
#endif
    return 0;
}

class LoadingController : public QObject {
public:
    LoadingController(IAppContext* context, const DocumentPtr& doc, const FilePath& path)
        : QObject(context), m_context(context), m_document(doc), m_path(path),
          m_session(std::make_shared<LoadingSession>())
    {
        ++activeLoadCount;
        m_document->setLoading(true);
        const auto properties = AppModule::get()->properties();
        m_progressive = properties->progressiveLoading && !environmentOff("MAYO_PROGRESSIVE_LOADING");
        m_cacheEnabled = m_progressive && properties->previewCache && !environmentOff("MAYO_PREVIEW_CACHE");
        m_guiDoc = context->guiApp()->findGuiDocument(doc);
        if (m_progressive)
            m_guiDoc->beginProgressiveLoading();

        for (WidgetGuiDocument* widget : context->widgetMain()->findChildren<WidgetGuiDocument*>()) {
            if (widget->documentIdentifier() != doc->identifier())
                continue;
            m_viewWidget = widget->view()->widget();
            m_banner = new QLabel(m_viewWidget);
            m_banner->setAttribute(Qt::WA_TransparentForMouseEvents);
            m_banner->setStyleSheet("QLabel { color: white; background: rgba(30,34,40,210); padding: 7px; border-radius: 4px; }");
            m_banner->move(12, 12);
            this->setBanner(loadingTr("Loading model... You can rotate and zoom as parts appear."));
            m_connections.add(widget->view()->signalFrameRendered.connectSlot([this] {
                if (m_finished)
                    return;
                if (m_firstFrameMs < 0. && (m_guiDoc->previewDisplayedCount() > 0
                        || m_guiDoc->finalMappedCount() > 0
                        || (m_exactPublicationStarted && !m_guiDoc->graphicsBoundingBox().IsVoid()))) {
                    m_firstFrameMs = elapsedMs(m_session->start);
                    m_previewBeforeWorkerDone = !m_session->workerDone.load();
                    m_geometryCompletedAtFirstFrame = m_session->geometryCompleted.load();
                    const auto total = m_session->geometryTotal.load();
                    m_firstFrameBeforeGeometryComplete = total > 0
                            && m_geometryCompletedAtFirstFrame < total
                            && m_session->geometryCompleteMs.load() < 0.;
                    m_session->acknowledgeFirstFrame();
                }
            }));
            break;
        }
        m_connections.add(doc->signalCloseRequested.connectSlot([this] { this->cancel(); }));
        QObject::connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit,
                         this, [this] { this->cancel(); });

        auto params = std::make_shared<FrozenParameters>();
        const auto io = AppModule::get()->ioSystem();
        params->format = io->probeFormat(path);
        if (const auto factory = io->findFactoryReader(params->format))
            params->reader = factory->createProperties(params->format, nullptr);
        if (params->reader) {
            const auto source = AppModule::get()->ioParametersProvider()->findReaderParameters(params->format);
            PropertyValueConversion conversion;
            if (source) {
                for (Property* to : params->reader->properties()) {
                    for (const Property* from : source->properties()) {
                        if (to->name().key == from->name().key)
                            conversion.fromVariant(to, conversion.toVariant(*from));
                    }
                }
            }
        }
        const BRepMeshingOptions meshing = properties->meshingOptions();
        const QByteArray fingerprintParameters = parameterFingerprint(*params, meshing,
            context->guiApp()->application()->autoExpandCompoundToAssembly());
        const auto session = m_session;
        m_reportPath = loadingReportPath();
        m_diagnosticLogPath = m_reportPath + ".events.jsonl";
        if (qEnvironmentVariable("MAYO_LOADING_REPORT").isEmpty()) {
            // Independent default sessions must not truncate or interleave one
            // another's live diagnostics. Explicit report paths retain the
            // predictable sidecar name used by command-line investigations.
            m_diagnosticLogPath = QFileInfo(m_reportPath).absolutePath() + "/loading-"
                    + QDateTime::currentDateTimeUtc().toString("yyyyMMdd-HHmmss-zzz") + '-'
                    + QString::number(QCoreApplication::applicationPid()) + '-'
                    + QString::number(doc->identifier()) + ".events.jsonl";
        }
        const QString diagnosticLog = m_diagnosticLogPath;
        const bool progressive = m_progressive;
        const bool cacheEnabled = m_cacheEnabled && params->format == IO::Format_STEP;
        const std::size_t meshWorkers = previewWorkerCount();
        m_taskId = context->taskMgr()->newTask([=](TaskProgress* progress) {
            const auto canceled = [=] { return session->canceled.load() || progress->isAbortRequested(); };
            LoadingDiagnostics diagnostics(diagnosticLog, path, session->start);
            std::vector<PreviewPtr> cacheContents;
            std::size_t cacheBytes = 0;
            bool cacheAdmissible = cacheEnabled;
            QString cacheKey;
            bool selfContained = false;
            try {
                if (cacheEnabled) {
                    progress->setStep("Checking preview cache");
                    const auto start = Clock::now();
                    cacheKey = sourceFingerprint(path, fingerprintParameters, canceled);
                    session->sourceHashMs = elapsedMs(start);
                    const auto readStart = Clock::now();
                    if (!cacheKey.isEmpty()) {
                        session->cacheHit = PreviewCache().load(cacheKey,
                            [&](PreviewPtr p) {
                                if (!session->enqueue(p, progress))
                                    return false;
                                ++session->products;
                                session->triangles += p->triangleCount;
                                session->instances += p->instances.size();
                                return true;
                            }, canceled);
                    }
                    session->cacheReadMs = elapsedMs(readStart);
                }
                if (!canceled()) {
                    // Scope the pool inside the import: on every failure path it
                    // cancels and joins before callbacks/progress captures expire.
                    std::unique_ptr<PreviewMeshPipeline> meshPipeline;
                    std::uint64_t nextPreviewId = 0;
                    bool firstPartialFrame = false;
                    const auto publishConverted = [=](MeshPreview&& preview,
                            const PreviewMeshPipeline::IsCanceled& meshCanceled) {
                        if (meshCanceled())
                            return false;
                        if (preview.shape.IsNull())
                            return true;
                        {
                            std::lock_guard<std::mutex> lock(session->mutex);
                            ++session->products;
                            session->triangles += preview.triangleCount;
                            session->instances += preview.instances.size();
                        }
                        auto packet = std::make_shared<const MeshPreview>(std::move(preview));
                        return session->enqueue(std::move(packet), progress, meshCanceled);
                    };
                    const auto finishPreviewWork = [&] {
                        if (!meshPipeline)
                            return true;
                        const bool ok = meshPipeline->finish();
                        session->meshStatistics = meshPipeline->statistics();
                        session->conversionPreviewMs += session->meshStatistics.computeMs;
                        meshPipeline.reset();
                        return ok;
                    };
                    IO::Reader::PartialShapeCallback partialShape;
                    IO::Reader::GeometryProgressCallback geometryProgress;
                    if (progressive && !session->cacheHit) {
                        geometryProgress = [=](std::size_t completed, std::size_t total) {
                            session->geometryTotal.store(total);
                            session->geometryCompleted.store(completed);
                            if (total > 0 && completed == total)
                                session->geometryCompleteMs.store(elapsedMs(session->start));
                        };
                        partialShape = [&](IO::Reader::PartialShape&& part) {
                            if (canceled())
                                return false;
                            const auto id = ++nextPreviewId;
                            const bool pooled = firstPartialFrame;
                            auto job = [part = std::move(part), id, pooled, session, meshWorkers](
                                    const PreviewMeshPipeline::IsCanceled& meshCanceled) mutable {
                                if (pooled && session->geometryCompleteMs.load() < 0.)
                                    session->meshJobsBeforeGeometryComplete.fetch_add(1);
                                // Each worker owns a deep copy; never share TaskProgress
                                // mutations or nest OCCT face-level worker pools here.
                                // The first/serial product can use OCCT's own parallel
                                // mesher while no background product workers exist.
                                MeshPreview preview = ProgressiveMesh::computeDetached(
                                    part.shape, part.instances, nullptr, meshCanceled,
                                    !pooled || meshWorkers == 0);
                                preview.productId = id;
                                part = {}; // Release copied BRep before display-queue waits.
                                return preview;
                            };
                            if (!firstPartialFrame) {
                                const auto previewStart = Clock::now();
                                MeshPreview preview = job(canceled);
                                session->conversionPreviewMs += elapsedMs(previewStart);
                                const bool visible = !preview.shape.IsNull();
                                if (!publishConverted(std::move(preview), canceled))
                                    return false;
                                if (!visible)
                                    return true;
                                firstPartialFrame = true;
                                return session->awaitFirstFrame(progress);
                            }
                            if (!meshPipeline) {
                                meshPipeline = std::make_unique<PreviewMeshPipeline>(meshWorkers,
                                    std::max(std::size_t(1), meshWorkers), publishConverted, canceled);
                            }
                            return meshPipeline->submit(std::move(job));
                        };
                    }
                    session->success = io->importInDocument(IO::System::ArgsImport()
                        .setTargetDocument(doc)
                        .setFilepath(path)
                        .setParametersProvider(params.get())
                        .setMessenger(AppModule::get())
                        .setTaskProgress(progress)
                        .setPartialShape(std::move(partialShape))
                        .setGeometryProgress(std::move(geometryProgress))
                        .setTransferDiagnostic([&](MessageType type, std::string_view message) {
                            diagnostics.emitMessage(type, message);
                        })
                        .setStageFinished([=](IO::System::ImportStage stage, double ms) {
                            session->stageMs[std::size_t(stage)] += ms;
                        })
                        .setTransferCompleted([&](const NCollection_Sequence<TDF_Label>& labels, const IO::Reader& reader) {
                            if (!finishPreviewWork()) {
                                session->cancel();
                                return;
                            }
                            selfContained = reader.isSelfContained();
                            Bnd_Box bounds;
                            for (const TDF_Label& label : labels) {
                                if (XCaf::isShape(label))
                                    bounds.Add(ProgressiveMesh::finiteBounds(XCaf::shape(label)));
                            }
                            std::lock_guard<std::mutex> lock(session->mutex);
                            session->bounds = bounds;
                            session->boundsReady = true;
                        })
                        .setEntityPostProcess([&](TDF_Label label, TaskProgress* subProgress) {
                            const bool previewedDuringConversion = session->geometryTotal.load() > 0;
                            if (!progressive) {
                                BRepMeshingUtils::compute(label, meshing, subProgress);
                                return;
                            }
                            const auto computeFinal = [&] {
                                const auto start = Clock::now();
                                const auto result = ProgressiveMesh::computeFinal(label, meshing, subProgress, canceled);
                                session->finalMeshMs += elapsedMs(start);
                                return result;
                            };
                            if (session->cacheHit
                                    || (previewedDuringConversion && (!cacheAdmissible || cacheKey.isEmpty()))) {
                                if (computeFinal() == ProgressiveMesh::Result::Aborted)
                                    session->cancel();
                                return;
                            }
                            const auto publish = [&](MeshPreview&& preview) {
                                preview.rootBounds = session->bounds;
                                if (!previewedDuringConversion) {
                                    preview.productId = ++session->products;
                                    session->triangles += preview.triangleCount;
                                    session->instances += preview.instances.size();
                                }
                                auto packet = std::make_shared<const MeshPreview>(std::move(preview));
                                if (cacheAdmissible && !cacheKey.isEmpty()) {
                                    cacheBytes += packet->estimatedBytes;
                                    if (cacheBytes <= std::size_t(PreviewCache::MaxFileBytes))
                                        cacheContents.push_back(packet);
                                    else {
                                        cacheAdmissible = false;
                                        cacheContents.clear();
                                    }
                                }
                                // Early conversion snapshots are already visible. Build
                                // styled final-quality cache data without displaying a
                                // second copy of every occurrence in the current session.
                                if (previewedDuringConversion)
                                    return !canceled();
                                return session->enqueue(std::move(packet), progress);
                            };
                            // Conversion previews already keep the view populated. Mesh
                            // the complete source once at the requested final quality,
                            // then copy its existing meshes for the reusable cache. Do
                            // not start a separate mesher for each cached product.
                            auto result = ProgressiveMesh::Result::Completed;
                            if (previewedDuringConversion) {
                                result = computeFinal();
                                if (result == ProgressiveMesh::Result::Completed) {
                                    const auto snapshotStart = Clock::now();
                                    // Final meshing has consumed this progress portion;
                                    // cache extraction must not advance it a second time.
                                    result = ProgressiveMesh::snapshotMeshed(label, nullptr, publish, canceled);
                                    session->cacheSnapshotMs += elapsedMs(snapshotStart);
                                }
                            }
                            else {
                                result = ProgressiveMesh::compute(label, meshing, subProgress, publish, canceled);
                            }
                            if (result == ProgressiveMesh::Result::Aborted)
                                session->cancel();
                        })
                        .setEntityPostProcessRequiredIf(&IO::formatProvidesBRep)
                        .setEntityPostProcessInfoProgress(20, "Preparing parts for display")
                        .setPublishEntities([=](const NCollection_Sequence<TDF_Label>& labels) {
                            session->entities = labels;
                        })
                    );
                    if (meshPipeline) {
                        if (!session->success)
                            meshPipeline->cancel();
                        finishPreviewWork();
                    }
                }
                if (session->success && !canceled()) {
                    // No code below this point reads or changes the source document,
                    // its labels, geometry or triangulations. Cache packets own deep
                    // copies, so exact-model publication need not wait for disk I/O.
                    session->documentReadyMs = elapsedMs(session->start);
                    session->documentReady.store(true);
                }
                if (session->success && selfContained && cacheAdmissible && !session->cacheHit
                        && !cacheKey.isEmpty() && !cacheContents.empty() && !canceled()) {
                    progress->setStep("Saving reusable preview");
                    const auto writeStart = Clock::now();
                    try {
                        // A source edited during import must not populate an old key.
                        if (cacheKey == sourceFingerprint(path, fingerprintParameters, canceled))
                            session->cacheSaved = PreviewCache().save(cacheKey, cacheContents, canceled);
                    }
                    catch (const Standard_Failure& err) {
                        AppModule::get()->emitWarning(err.GetMessageString()
                            ? err.GetMessageString() : "Could not save the optional preview cache");
                    }
                    catch (const std::exception& err) {
                        AppModule::get()->emitWarning(err.what());
                    }
                    catch (...) {
                        AppModule::get()->emitWarning("Could not save the optional preview cache");
                    }
                    session->cacheWriteMs = elapsedMs(writeStart);
                }
            }
            catch (const Standard_Failure& err) {
                AppModule::get()->emitError(err.GetMessageString() ? err.GetMessageString() : "CAD import failed");
                session->success = false;
            }
            catch (const std::exception& err) {
                AppModule::get()->emitError(err.what());
                session->success = false;
            }
            catch (...) {
                AppModule::get()->emitError("Unexpected error while loading the model");
                session->success = false;
            }
            if (canceled()) {
                session->cancel();
                session->success = false;
            }
            session->workerMs = elapsedMs(session->start);
            // Release/acquire handoff: after this store, the worker no longer accesses
            // the document, its model tree, preview bounds, or result statistics.
            session->workerDone.store(true);
        });
        context->taskMgr()->setTitle(m_taskId, path.filename().u8string());
        context->taskMgr()->setAllowsInteraction(m_taskId, true);
        m_connections.add(context->taskMgr()->signalAbortRequested.connectSlot([this](TaskId id) {
            if (id == m_taskId)
                this->cancel(false);
        }));
        context->taskMgr()->run(m_taskId, TaskAutoDestroy::Off);
        m_timer = new QTimer(this);
        m_timer->setTimerType(Qt::PreciseTimer);
        m_timer->setInterval(16);
        QObject::connect(m_timer, &QTimer::timeout, this, [this] { this->tick(); });
        m_timer->start();
        context->updateControlsEnabledStatus();
    }

    ~LoadingController() override {
        m_session->cancel();
        delete m_banner;
    }

private:
    void setBanner(const QString& text) {
        if (m_banner) {
            m_banner->setText(text);
            m_banner->adjustSize();
            m_banner->show();
            m_banner->raise();
        }
    }

    void cancel(bool notifyTask = true) {
        if (m_finished)
            return;
        m_session->cancel();
        this->setBanner(loadingTr("Canceling... Waiting for the current CAD operation to finish."));
        if (notifyTask)
            m_context->taskMgr()->requestAbort(m_taskId);
    }

    void tick() {
        if (m_finished)
            return;
        try {
            this->tickImpl();
        }
        catch (const Standard_Failure& err) {
            AppModule::get()->emitError(err.GetMessageString() ? err.GetMessageString() : "Model display failed");
            m_displayFailed = true;
            this->cancel();
        }
        catch (const std::exception& err) {
            AppModule::get()->emitError(err.what());
            m_displayFailed = true;
            this->cancel();
        }
    }

    void tickImpl() {
        const auto uiStart = Clock::now();
        const bool workerDone = m_session->workerDone.load()
                && m_context->taskMgr()->waitForDone(m_taskId, 0);
        const bool documentReady = m_session->documentReady.load();
        if (m_session->canceled) {
            m_session->discardPreviews();
            if (workerDone) {
                m_guiDoc->cancelProgressiveLoading();
                this->finish(false);
            }
            return;
        }

        if (!m_boundsApplied) {
            std::lock_guard<std::mutex> lock(m_session->mutex);
            if (m_session->boundsReady) {
                m_guiDoc->setProgressiveViewBounds(m_session->bounds, true);
                m_boundsApplied = true;
            }
        }

        if (workerDone && !m_session->success) {
            m_guiDoc->cancelProgressiveLoading();
            this->finish(false);
            return;
        }
        if (documentReady && !m_exactPublished) {
            m_session->discardPreviews();
            const auto publishStart = Clock::now();
            m_exactPublicationAt = elapsedMs(m_session->start);
            m_exactPublicationStarted = true;
            // The worker has released the source document in both progressive
            // and ordinary loading. Mapping can now read labels and fit bounds
            // even while the loading task finishes detached cache I/O.
            m_guiDoc->notifyModelPublished();
            m_document->addEntityTreeNodeSequence(m_session->entities);
            m_treePublishMs += elapsedMs(publishStart);
            m_exactPublished = true;
            if (m_progressive)
                m_guiDoc->endProgressiveLoading();
            this->setBanner(loadingTr("Preparing exact model... Rotation and zoom remain available."));
        }
        if (m_progressive && !documentReady && !workerDone) {
            const size_t initialCount = m_guiDoc->previewDisplayedCount();
            // Drain several cheap products in a frame, rather than artificially limiting
            // large assemblies to one product every 16 ms. Only one product may be queued
            // in the GUI at once, keeping the worker's memory backpressure effective.
            constexpr size_t objectLimit = 256;
            for (size_t batches = 0; batches < objectLimit && elapsedMs(uiStart) < 8.; ++batches) {
                if (!m_guiDoc->hasPendingMappings()) {
                    auto preview = m_session->takePreview();
                    if (!preview)
                        break;
                    if (!m_boundsApplied && !preview->rootBounds.IsVoid())
                        m_guiDoc->setProgressiveViewBounds(preview->rootBounds);
                    m_guiDoc->addMeshPreview(std::move(preview));
                }
                const size_t displayed = m_guiDoc->previewDisplayedCount() - initialCount;
                if (displayed >= objectLimit)
                    break;
                m_guiDoc->processPendingMappings(std::max(0., 8. - elapsedMs(uiStart)), objectLimit - displayed);
                if (m_guiDoc->hasPendingMappings())
                    break;
            }
        }
        else if (m_progressive && elapsedMs(uiStart) < 8.) {
            m_guiDoc->processPendingMappings(8. - elapsedMs(uiStart), 256);
        }
        if (m_progressive)
            m_guiDoc->flushProgressiveUpdates();
        const double uiMs = elapsedMs(uiStart);
        m_presentationCpuMs += uiMs;
        m_maxUiBatchMs = std::max(m_maxUiBatchMs, uiMs);
        // Keep pending CPU work moving without imposing one rendered frame per small batch.
        // The time budget still yields to navigation/paint events. Idle import polling stays
        // at 16 ms so a slow file read does not spin the UI thread.
        m_timer->setInterval(m_guiDoc->hasPendingMappings() || m_session->hasQueuedPreviews() ? 1 : 16);

        if (m_exactPublished && !m_guiDoc->isProgressiveLoading()) {
            bool hierarchyPending = false;
            for (const WidgetModelTree* tree : m_context->widgetMain()->findChildren<WidgetModelTree*>()) {
                if (tree->hasPopulationFailed(m_document->identifier())) {
                    m_displayFailed = true;
                    this->cancel();
                    return;
                }
                hierarchyPending = hierarchyPending || tree->hasPendingPopulation(m_document->identifier());
            }
            if (hierarchyPending)
                return;

            if (m_presentationCompleteAt < 0.)
                m_presentationCompleteAt = elapsedMs(m_session->start);
            // Keep the existing cancellation/close ownership until the task
            // has stopped. Cache I/O now overlaps final presentation, but any
            // remaining cache work is still included in the real ready time.
            if (!workerDone)
                return;

            if (m_readyAt < 0.) {
                m_readyAt = elapsedMs(m_session->start);
                // Allow the scheduled paint event to report an actual rendered frame.
                m_guiDoc->graphicsScene()->redraw();
                return;
            }
            if (m_firstFrameMs >= 0. || !m_viewWidget || !m_viewWidget->isVisible()
                    || elapsedMs(m_session->start) - m_readyAt > 1000.)
                this->finish(true);
        }
    }

    void writeReport(bool ok) {
        QJsonObject json;
        json["schema"] = 1;
        json["file"] = filepathTo<QString>(m_path);
        json["diagnostic_log"] = m_diagnosticLogPath;
        json["status"] = ok ? "complete" : (m_session->canceled && !m_displayFailed ? "canceled" : "failed");
        json["occt_version"] = OCC_VERSION_COMPLETE;
        json["progressive"] = m_progressive;
        json["preview_cache_hit"] = m_session->cacheHit;
        json["preview_cache_saved"] = m_session->cacheSaved;
        json["read_ms"] = m_session->stageMs[0];
        json["transfer_ms"] = m_session->stageMs[1];
        json["mesh_ms"] = m_session->stageMs[2];
        json["mesh_preview_prepare_ms"] = m_session->stageMs[2];
        json["source_hash_ms"] = m_session->sourceHashMs;
        json["cache_read_ms"] = m_session->cacheReadMs;
        json["cache_write_ms"] = m_session->cacheWriteMs;
        json["preview_queue_wait_ms"] = m_session->queueWaitMs;
        json["first_frame_handoff_ms"] = m_session->firstFrameWaitMs;
        json["conversion_preview_ms"] = m_session->conversionPreviewMs;
        json["bulk_final_mesh_ms"] = m_session->finalMeshMs;
        json["cache_snapshot_ms"] = m_session->cacheSnapshotMs;
        const auto& meshStats = m_session->meshStatistics;
        json["preview_worker_count"] = double(meshStats.workerCount);
        json["preview_max_inflight_jobs"] = double(meshStats.maxInFlight);
        json["preview_peak_active_jobs"] = double(meshStats.peakActive);
        json["preview_peak_inflight_jobs"] = double(meshStats.peakInFlight);
        json["preview_mesh_jobs"] = double(meshStats.completed);
        json["preview_mesh_jobs_before_geometry_complete"] =
                double(m_session->meshJobsBeforeGeometryComplete.load());
        json["preview_pipeline_wait_ms"] = meshStats.submitWaitMs;
        json["geometry_total_products"] = double(m_session->geometryTotal.load());
        json["geometry_completed_at_first_frame"] = double(m_geometryCompletedAtFirstFrame);
        const double geometryCompleteMs = m_session->geometryCompleteMs.load();
        json["geometry_complete_ms"] = geometryCompleteMs >= 0.
                ? QJsonValue(geometryCompleteMs) : QJsonValue(QJsonValue::Null);
        json["first_frame_before_geometry_complete"] = m_firstFrameBeforeGeometryComplete
                && geometryCompleteMs >= 0. && m_firstFrameMs < geometryCompleteMs;
        json["worker_complete_ms"] = m_session->workerMs;
        json["document_ready_ms"] = m_session->documentReadyMs >= 0.
                ? QJsonValue(m_session->documentReadyMs) : QJsonValue(QJsonValue::Null);
        json["exact_publication_ms"] = m_exactPublicationAt >= 0.
                ? QJsonValue(m_exactPublicationAt) : QJsonValue(QJsonValue::Null);
        json["presentation_complete_ms"] = m_presentationCompleteAt >= 0.
                ? QJsonValue(m_presentationCompleteAt) : QJsonValue(QJsonValue::Null);
        json["final_presentation_ms"] = m_presentationCompleteAt >= 0. && m_exactPublicationAt >= 0.
                ? QJsonValue(m_presentationCompleteAt - m_exactPublicationAt) : QJsonValue(QJsonValue::Null);
        json["progressive_redraws"] = double(m_guiDoc->progressiveRedrawCount());
        json["final_progressive_redraws"] = double(m_guiDoc->progressiveFinalRedrawCount());
        json["first_frame_ms"] = m_firstFrameMs >= 0. ? QJsonValue(m_firstFrameMs) : QJsonValue(QJsonValue::Null);
        json["preview_before_worker_complete"] = m_previewBeforeWorkerDone;
        json["ready_ms"] = m_readyAt >= 0. ? QJsonValue(m_readyAt) : QJsonValue(QJsonValue::Null);
        json["presentation_cpu_ms"] = m_presentationCpuMs;
        json["tree_publish_ms"] = m_treePublishMs;
        json["max_ui_batch_ms"] = m_maxUiBatchMs;
        json["total_ms"] = elapsedMs(m_session->start);
        json["process_cpu_ms"] = std::max(0., processCpuTimeMs() - m_session->cpuStartMs);
        json["preview_products"] = double(m_session->products);
        json["preview_instances"] = double(m_guiDoc->previewDisplayedCount());
        json["exact_instances"] = double(m_guiDoc->finalMappedCount());
        json["preview_triangles"] = double(m_session->triangles);
        json["peak_queued_preview_bytes"] = double(m_session->peakQueuedBytes);
        json["process_peak_memory_bytes"] = double(processPeakMemory());

        const QString& path = m_reportPath;
        QDir().mkpath(QFileInfo(path).absolutePath());
        QSaveFile out(path);
        if (out.open(QIODevice::WriteOnly)) {
            out.write(QJsonDocument(json).toJson(QJsonDocument::Indented));
            if (out.commit())
                AppModule::get()->emitInfo("Loading report: " + path.toStdString());
        }
    }

    void finish(bool ok) {
        m_finished = true;
        m_timer->stop();
        this->writeReport(ok);
        m_session->discardPreviews();
        m_context->taskMgr()->destroy(m_taskId);
        m_document->setLoading(false);
        if (!ok)
            m_context->guiApp()->application()->closeDocument(m_document);
        if (m_banner)
            m_banner->hide();
        m_context->updateControlsEnabledStatus();
        anyLoadFailed = anyLoadFailed || !ok;
        --activeLoadCount;
        if (activeLoadCount == 0 && qEnvironmentVariableIntValue("MAYO_QUIT_AFTER_LOAD") != 0) {
            const int result = anyLoadFailed ? 1 : 0;
            QTimer::singleShot(0, QCoreApplication::instance(), [result] { QCoreApplication::exit(result); });
        }
        this->deleteLater();
    }

    IAppContext* m_context = nullptr;
    DocumentPtr m_document;
    FilePath m_path;
    QString m_reportPath;
    QString m_diagnosticLogPath;
    std::shared_ptr<LoadingSession> m_session;
    GuiDocument* m_guiDoc = nullptr;
    QTimer* m_timer = nullptr;
    QPointer<QWidget> m_viewWidget;
    QPointer<QLabel> m_banner;
    TaskId m_taskId = TaskId_null;
    bool m_progressive = true;
    bool m_cacheEnabled = true;
    bool m_exactPublicationStarted = false;
    bool m_exactPublished = false;
    bool m_boundsApplied = false;
    bool m_finished = false;
    bool m_displayFailed = false;
    bool m_previewBeforeWorkerDone = false;
    bool m_firstFrameBeforeGeometryComplete = false;
    std::size_t m_geometryCompletedAtFirstFrame = 0;
    double m_firstFrameMs = -1.;
    double m_exactPublicationAt = -1.;
    double m_presentationCompleteAt = -1.;
    double m_readyAt = -1.;
    double m_presentationCpuMs = 0.;
    double m_treePublishMs = 0.;
    double m_maxUiBatchMs = 0.;
    ScopedSignalConnections<> m_connections;
};

} // namespace

void ProgressiveLoader::start(IAppContext* context, const DocumentPtr& document, const FilePath& filepath)
{
    new LoadingController(context, document, filepath);
}

} // namespace Mayo
