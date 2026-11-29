/****************************************************************************
** Copyright (c) 2026, Mayo contributors
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#pragma once

#include <QtCore/QObject>

namespace Mayo {

class TestViewNavigation : public QObject {
    Q_OBJECT
private slots:
    void loadingViewCubeClick_test();
    void loadingViewCubeClick_test_data();
    void loadingModelClickIsBlocked_test();
    void loadingWheelNavigationPreservesCamera_test();
    void navigationDrawsOnce_test();
    void navigationDrawsOnce_test_data();
    void navigationExplicitRedraws_test();
    void navigationComputedPresentation_test();
    void modelTreeRepeatedInstanceSelection_test();
    void modelTreePublishedLoadingSelection_test();
    void modelTreeSelectionIndexLifecycle_test();
};

} // namespace Mayo
