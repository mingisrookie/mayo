/****************************************************************************
** Copyright (c) 2026, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#pragma once

#include "../base/mesh_preview.h"

#include <QtCore/QString>

#include <functional>
#include <memory>
#include <vector>

namespace Mayo {

// Content-addressed, optional display-only cache. Callers must establish that the
// key covers the complete source and import/mesh settings and that the model has
// no external dependencies. Cache failure always falls back to normal importing.
class PreviewCache {
public:
    using PreviewPtr = std::shared_ptr<const MeshPreview>;
    using Publish = std::function<bool(PreviewPtr)>;
    using IsCanceled = std::function<bool()>;
    static constexpr int FormatVersion = 2;

    // Disk space, decoded memory, one serialized packet and queued snapshots
    // have separate limits. A large assembly is not retained as one QByteArray
    // or rejected merely because its total snapshots exceed the queue budget.
    static constexpr qint64 MaxFileBytes = qint64(1024) * 1024 * 1024;
    static constexpr qint64 MaxDirectoryBytes = qint64(4096) * 1024 * 1024;
    static constexpr qint64 MaxDecodedBytes = qint64(512) * 1024 * 1024;
    static constexpr qint64 MaxPacketBytes = qint64(256) * 1024 * 1024;
    static constexpr qint64 MaxQueuedBytes = qint64(32) * 1024 * 1024;

    enum class ContentKind { ConversionPreview = 1, FinalSnapshot = 2 };
    static const char* contentKindName(ContentKind kind);

    struct Limits {
        qint64 fileBytes = MaxFileBytes;
        qint64 directoryBytes = MaxDirectoryBytes;
        qint64 decodedBytes = MaxDecodedBytes;
        qint64 packetBytes = MaxPacketBytes;
        qint64 queuedBytes = MaxQueuedBytes;
    };

    struct Statistics {
        ContentKind contentKind = ContentKind::FinalSnapshot;
        quint64 fileBytes = 0;
        quint64 decodedBytes = 0;
        quint64 peakQueuedBytes = 0;
        quint64 peakPacketBytes = 0;
        quint64 products = 0;
        quint64 instances = 0;
        quint64 triangles = 0;
        double checksumMs = 0.;
        double validationMs = 0.;
        double decodeMs = 0.;
        double publishMs = 0.;
        double writeMs = 0.;
        double writerLifetimeMs = 0.;
        double queueWaitMs = 0.;
    };

    struct Diagnostic {
        enum class Kind { Miss, Hit, Saved, Skipped, Failed, Canceled };
        Kind kind = Kind::Failed;
        QString code;
        QString reason;
        quint64 bytes = 0;
        quint64 limitBytes = 0;
        quint64 productId = 0;
    };
    using ReportDiagnostic = std::function<void(const Diagnostic&)>;

    // One writer thread owns the temporary file. append() accepts immutable
    // detached packets through a bounded queue; no source XDE is retained.
    // Nothing is committed until finish() receives the revalidated source key.
    class Writer {
    public:
        ~Writer();
        Writer(const Writer&) = delete;
        Writer& operator=(const Writer&) = delete;
        bool append(PreviewPtr preview);
        bool finish(const QString& revalidatedKey);
        void discard(const QString& code, const QString& reason);
        bool hasFailed() const;
        Statistics statistics() const;

    private:
        friend class PreviewCache;
        struct Private;
        explicit Writer(std::unique_ptr<Private> impl);
        std::unique_ptr<Private> d;
    };

    // An override is useful for isolated tests; an empty path selects directory().
    explicit PreviewCache(QString directoryOverride = {});
    PreviewCache(QString directoryOverride, Limits limits);

    static QString directory();
    // Only a 64-character SHA-256 hexadecimal key is accepted.
    // The complete payload is validated before the first preview is published.
    bool load(const QString& key, const Publish& publish, const IsCanceled& isCanceled = {},
              const ReportDiagnostic& report = {}, Statistics* statistics = nullptr) const;
    bool save(
        const QString& key, const std::vector<PreviewPtr>& previews,
        const IsCanceled& isCanceled = {}, const ReportDiagnostic& report = {}
    ) const;
    std::unique_ptr<Writer> createWriter(const QString& key, ContentKind kind,
                                       IsCanceled isCanceled = {}, ReportDiagnostic report = {}) const;

private:
    QString filePath(const QString& key) const;
    void trimDirectory(const QString& preservePath) const;

    QString m_directory;
    Limits m_limits;
};

} // namespace Mayo
