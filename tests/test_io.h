/****************************************************************************
** Copyright (c) 2016, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#pragma once

#include <QtCore/QObject>

namespace Mayo {

namespace IO { class System; }

class TestIO : public QObject {
    Q_OBJECT
private slots:
    void DxfReader_getPlainMText_test();
    void DxfReader_getPlainMText_test_data();
    void DxfReader_lwPolylineClosedDuplicateLastVertex_test();
    void DxfReader_replaceTextControlCodes_test();
    void DxfReader_replaceTextControlCodes_test_data();

    void ImageWriter_emptyTransfer_test();
    void ImageWriter_backgroundGradientFill_test();
    void ImageWriter_backgroundGradientFill_test_data();
    void ImageWriter_writeValidPngFile_test();
    void ImageWriter_writeValidPngFile_test_data();

    void OccStaticVariablesRollback_test();
    void OccStaticVariablesRollback_test_data();

    void StepPartial_nestedAssembly_test();
    void StepPartial_nestedAssembly_test_data();
    void StepPartial_reusesConvertedProducts_test();
    void StepPartial_finalRegularity_test();
    void StepPartial_cancelBeforeConversion_test();
    void StepPartial_cancelBetweenProducts_test();
    void StepPartial_externalReferencesFallback_test();
    void StepPartial_emptyIndependentRoot_test();
    void StepPartial_emptyIndependentRoot_test_data();
    void StepPartial_ambiguousEmptyProductFallback_test();
    void StepPartial_ambiguousEmptyProductFallback_test_data();
    void StepPartial_diagnosticBeforeTransferCompletion_test();
    void StepPartial_diagnosticBeforeTransferCompletion_test_data();

    void Regression_bugGitHub166_test();
    void Regression_bugGitHub166_test_data();
    void Regression_bugGitHub258_test();
    void Regression_bugGitHub332_test();

    void System_importInDocument_catchVrmlReaderSendFail_test();
    void System_importInDocumentReaderException_test();
    void System_importInDocumentReaderException_test_data();
    void System_importInDocumentMultipleFilesReadFailure_test();
    void System_importDeferredPublication_test();
    void System_importCancelBeforePublication_test();
    void System_importPostProcessFailure_test();
    void System_importReaderLifetime_test();
    void System_importReaderLifetime_test_data();
    void System_importStepReaderReleased_test();
    void System_importStepReaderReleased_test_data();
    void System_exportItemsWriterException_test();
    void System_exportItemsWriterException_test_data();
    void System_probeFormatDirect_test();
    void System_probeFormat_test();
    void System_probeFormat_test_data();

    void initTestCase();
    void cleanupTestCase();

private:
    IO::System* m_ioSystem = nullptr;
};

} // namespace Mayo
