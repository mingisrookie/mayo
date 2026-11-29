/****************************************************************************
** Copyright (c) 2026, Mayo contributors
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#pragma once

#include "../base/mesh_preview.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace Mayo {

// Bounded independent mesh work. Jobs may own detached geometry only, never
// reader bindings or source-document labels. All calls except submit/cancel/
// statistics are made by the owning import thread. Publication runs on workers
// and must accept the supplied cancellation predicate when applying backpressure.
class PreviewMeshPipeline {
public:
    using IsCanceled = std::function<bool()>;
    using Job = std::function<MeshPreview(const IsCanceled&)>;
    using Publish = std::function<bool(MeshPreview&&, const IsCanceled&)>;

    struct Statistics {
        std::size_t workerCount = 0;
        std::size_t maxInFlight = 0;
        std::size_t peakActive = 0;
        std::size_t peakInFlight = 0;
        std::size_t accepted = 0;
        std::size_t completed = 0;
        // Sum of elapsed compute durations, which can exceed wall time when
        // jobs overlap. Publication/queue waits are not included in computeMs.
        double computeMs = 0.;
        double submitWaitMs = 0.;
    };

    // Zero workers is the synchronous control path. Positive counts start a
    // fixed worker pool; maxInFlight bounds queued + computing + publishing jobs.
    PreviewMeshPipeline(
        std::size_t workerCount, std::size_t maxInFlight,
        Publish publish, IsCanceled isCanceled = {});
    ~PreviewMeshPipeline();
    PreviewMeshPipeline(const PreviewMeshPipeline&) = delete;
    PreviewMeshPipeline& operator=(const PreviewMeshPipeline&) = delete;

    bool submit(Job job);
    // Stop accepting work, drain and join. Rethrows the first job/publication
    // exception only after every worker has relinquished its detached shapes.
    bool finish();
    void cancel();
    Statistics statistics() const;

private:
    bool isCanceled() const;
    void runWorker();
    void runJob(Job job);
    void recordFailure(std::exception_ptr error);
    void join();

    Publish m_publish;
    IsCanceled m_externalCanceled;
    std::atomic<bool> m_canceled{false};
    mutable std::mutex m_mutex;
    std::condition_variable m_changed;
    std::deque<Job> m_jobs;
    std::vector<std::thread> m_threads;
    Statistics m_statistics;
    std::size_t m_active = 0;
    std::size_t m_inFlight = 0;
    std::size_t m_submitting = 0;
    bool m_accepting = true;
    std::exception_ptr m_error;
};

} // namespace Mayo
