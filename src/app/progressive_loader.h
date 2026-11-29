/****************************************************************************
** Copyright (c) 2026, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#pragma once

#include "../base/document_ptr.h"
#include "../base/filepath.h"

namespace Mayo {

class IAppContext;

// Owns the worker/UI handoff for a newly opened document. Original XDE data is
// never read by the GUI while the worker may still change it.
struct ProgressiveLoader {
    static void start(IAppContext* context, const DocumentPtr& document, const FilePath& filepath);
};

} // namespace Mayo
