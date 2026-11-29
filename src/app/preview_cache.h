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

    static constexpr qint64 MaxFileBytes = 128 * 1024 * 1024;
    static constexpr qint64 MaxDirectoryBytes = 512 * 1024 * 1024;

    // An override is useful for isolated tests; an empty path selects directory().
    explicit PreviewCache(QString directoryOverride = {});

    static QString directory();
    // Only a 64-character SHA-256 hexadecimal key is accepted.
    // The complete payload is validated before the first preview is published.
    bool load(const QString& key, const Publish& publish, const IsCanceled& isCanceled = {}) const;
    bool save(
        const QString& key, const std::vector<PreviewPtr>& previews,
        const IsCanceled& isCanceled = {}
    ) const;

private:
    QString filePath(const QString& key) const;
    void trimDirectory(const QString& preservePath) const;

    QString m_directory;
};

} // namespace Mayo
