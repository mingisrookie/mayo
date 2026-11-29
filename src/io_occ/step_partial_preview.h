/****************************************************************************
** Copyright (c) 2026, Mayo contributors
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#pragma once

#include "../base/io_reader.h"
#include <TDocStd_Document.hxx>
#include <string>
#include <vector>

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

struct StepProductOperationTiming {
    std::string progressScope;
    // Wall time between progress notifications, attributed to the latest named
    // OCCT scope. This is not an exclusive C++ function profiler.
    double elapsedMs = 0;
};

struct StepProductTiming {
    enum class Event { Started, Completed };
    Event event = Event::Started;
    int entityId = 0;
    int modelIndex = 0;
    std::size_t ordinal = 0;
    std::size_t totalProducts = 0;
    std::size_t instances = 0;
    bool transferSucceeded = false;
    bool hasShape = false;
    bool canceled = false;
    double transferMs = 0;
    double copyMs = 0;
    double publishMs = 0;
    std::vector<StepProductOperationTiming> operations;
};

using StepProductTimingCallback = std::function<void(const StepProductTiming&)>;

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
        const StepPartialPreviewDiagnosticCallback& diagnostic = {},
        const StepProductTimingCallback& productTiming = {});

} // namespace Mayo::IO::Private
