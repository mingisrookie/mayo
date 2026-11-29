/****************************************************************************
** Copyright (c) 2016, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#pragma once

#include <QtCore/QObject>
#include <QtTest/QtTest>

#include <functional>

class QGuiApplication;

namespace Mayo {

class TestApp : public QObject {
    Q_OBJECT
private slots:
    void BRepMeshingUtils_compute_allQualityLevels_test();
    void BRepMeshingUtils_compute_userDefined_test();
    void ProgressiveMesh_sharedInstances_test();
    void ProgressiveMesh_sharedInstances_test_data();
    void ProgressiveMesh_detachedSnapshots_test();
    void ProgressiveMesh_detachedSnapshots_test_data();
    void ProgressiveMesh_detachedConversionProduct_test();
    void ProgressiveMesh_rootTolerance_test();
    void ProgressiveMesh_rootTolerance_test_data();
    void ProgressiveMesh_cancel_test();
    void ProgressiveMesh_faceStyles_test();
    void ProgressiveMesh_faceStyles_test_data();
    void ProgressiveMesh_infiniteBounds_test();
    void ProgressiveMesh_snapshotMeshed_noMutation_test();
    void ProgressiveMesh_snapshotMeshed_cancel_test();
    void ProgressiveMesh_computeFinal_unboundedAndWire_test();
    void ProgressiveMesh_finalTopologyBatches_test();
    void ProgressiveMesh_finalTopologyBatches_test_data();
    void ProgressiveMesh_finalSharedTopology_test();
    void ProgressiveMesh_finalSharedVertexAndFreeEdges_test();
    void ProgressiveMesh_finalRelativeFallback_test();
    void ProgressiveMesh_finalExistingMeshes_test();
    void ProgressiveMesh_finalCancelAndDiagnostics_test();
    void ProgressiveMesh_finalMeshingStress_test();
    void ProgressiveMesh_finalMeshingStress_test_data();
    void PreviewMeshPipeline_overlapAndBounds_test();
    void PreviewMeshPipeline_cancelJoins_test();
    void PreviewMeshPipeline_cancelBlockedPublication_test();
    void PreviewMeshPipeline_exceptionJoins_test();
    void PreviewMeshPipeline_exceptionJoins_test_data();
    void PreviewMeshPipeline_publishReject_test();
    void PreviewMeshPipeline_destructorJoins_test();
    void PreviewMeshPipeline_destructorJoins_test_data();
    void PreviewMeshPipeline_cancelDuringMeshing_test();
    void PreviewMeshPipeline_meshSnapshots_test();
    void PreviewMeshPipeline_synchronous_test();
    void PreviewCache_roundTrip_test();
    void PreviewCache_invalidPayload_test();
    void PreviewCache_cancel_test();
    void PreviewCache_streamingColdWarm_test();
    void PreviewCache_streamingConcurrentProducers_test();
    void PreviewCache_streamingLargeAssembly_test();
    void PreviewCache_streamingSourceChange_test();
    void PreviewCache_streamingCancelAndAbandon_test();
    void PreviewCache_streamingLimits_test();
    void PreviewCache_streamingLimits_test_data();
    void PreviewCache_legacyRead_test();
    void AppModule_messageLifetime_test();

    void DocumentFilesWatcher_test();

    void FilePathConv_test();

    void QStringUtils_append_test();
    void QStringUtils_append_test_data();
    void QStringUtils_text_test();
    void QStringUtils_text_test_data();

    void RecentFiles_test();
    void RecentFiles_QPixmap_test();

    void AppUiState_test();

    void StringConv_test();

    void QtGuiUtils_test();
    void QtGuiUtils_toOccPixmap_test();
    void QtGuiUtils_toOccPixmap_nullPixmap_test();
    void QtGuiUtils_toOccPixmap_copy_test();
    void QtGuiUtils_toColor_test();
    void QtGuiUtils_toColor_test_data();
    void QtGuiUtils_toColor_NameOfColor_test();
    void QtGuiUtils_toColor_NameOfColor_test_data();

    void initTestCase();
    void cleanupTestCase();

private:
    void runWithinEventLoop(const std::function<void()>& fn, int delayMSec = 100);

    QGuiApplication* m_app = nullptr;
};

} // namespace Mayo
