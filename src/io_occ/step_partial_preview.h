/****************************************************************************
** Copyright (c) 2026, Mayo contributors
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#pragma once

#include "../base/io_reader.h"
#include <TDocStd_Document.hxx>
#include <string>

class STEPCAFControl_Reader;

namespace Mayo::IO::Private {

enum class StepPartialPreviewResult { Unsupported, Completed, Aborted };

struct StepPartialPreviewDiagnostic {
    enum class Kind { Fallback, SkippedEmptyRoot };
    Kind kind = Kind::Fallback;
    std::string code;
    std::string reason;
    // Original STEP # identifier; zero means a global condition or an entity
    // without a file identifier. Never present the model index as a STEP id.
    int entityId = 0;
    int modelIndex = 0;
};

using StepPartialPreviewDiagnosticCallback =
        std::function<void(const StepPartialPreviewDiagnostic&)>;

// Converts the distinct leaf products of a supported STEP assembly in the
// reader's existing transfer process. The subsequent ordinary XDE transfer
// reuses these bindings. Unsupported is returned before changing any binding.
// Call under the same OCCT CAF/static-variable lock as the normal transfer.
// A diagnostic is emitted synchronously before every Unsupported return, so a
// caller can record the cause before the potentially long ordinary transfer.
StepPartialPreviewResult stepPartialPreview(
        STEPCAFControl_Reader& reader,
        const Handle(TDocStd_Document)& document,
        TaskProgress* progress,
        const Reader::PartialShapeCallback& publish,
        const Reader::GeometryProgressCallback& geometryProgress = {},
        const StepPartialPreviewDiagnosticCallback& diagnostic = {});

} // namespace Mayo::IO::Private
