/****************************************************************************
** Copyright (c) 2026, Mayo contributors
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#pragma once

#include "../base/io_reader.h"
#include <TDocStd_Document.hxx>

class STEPCAFControl_Reader;

namespace Mayo::IO::Private {

enum class StepPartialPreviewResult { Unsupported, Completed, Aborted };

// Converts the distinct leaf products of a supported STEP assembly in the
// reader's existing transfer process. The subsequent ordinary XDE transfer
// reuses these bindings. Unsupported is returned before changing any binding.
// Call under the same OCCT CAF/static-variable lock as the normal transfer.
StepPartialPreviewResult stepPartialPreview(
        STEPCAFControl_Reader& reader,
        const Handle(TDocStd_Document)& document,
        TaskProgress* progress,
        const Reader::PartialShapeCallback& publish,
        const Reader::GeometryProgressCallback& geometryProgress = {});

} // namespace Mayo::IO::Private
