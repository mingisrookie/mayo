/****************************************************************************
** Copyright (c) 2026, Mayo contributors
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#include "preview_mesh_pipeline.h"

#include <gsl/util>
#include <algorithm>
#include <chrono>
#include <utility>

namespace Mayo {
namespace {
using Clock = std::chrono::steady_clock;
double elapsedMs(Clock::time_point from)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - from).count();
}
} // namespace

PreviewMeshPipeline::PreviewMeshPipeline(
        std::size_t workerCount, std::size_t maxInFlight, Publish publish, IsCanceled isCanceled)
    : m_publish(std::move(publish)), m_externalCanceled(std::move(isCanceled))
{
    m_statistics.workerCount = workerCount;
    m_statistics.maxInFlight = std::max(std::size_t(1), maxInFlight);
    try {
        for (std::size_t i = 0; i < workerCount; ++i)
            m_threads.emplace_back([this] { this->runWorker(); });
    }
    catch (...) {
        this->cancel();
        this->join();
        throw;
    }
}

PreviewMeshPipeline::~PreviewMeshPipeline()
{
    this->cancel();
    this->join();
}

bool PreviewMeshPipeline::isCanceled() const
{
    return m_canceled.load() || (m_externalCanceled && m_externalCanceled());
}

void PreviewMeshPipeline::cancel()
{
    m_canceled.store(true);
    m_changed.notify_all();
}

bool PreviewMeshPipeline::submit(Job job)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    ++m_submitting;
    auto submission = gsl::finally([&] {
        if (!lock.owns_lock())
            lock.lock();
        --m_submitting;
        m_changed.notify_all();
    });
    const auto start = Clock::now();
    bool waited = false;
    while (m_accepting && !this->isCanceled() && m_inFlight >= m_statistics.maxInFlight) {
        waited = true;
        m_changed.wait_for(lock, std::chrono::milliseconds(20));
    }
    if (waited)
        m_statistics.submitWaitMs += elapsedMs(start);
    if (!m_accepting || this->isCanceled())
        return false;
    if (m_statistics.workerCount != 0)
        m_jobs.push_back(std::move(job));
    ++m_inFlight;
    ++m_statistics.accepted;
    m_statistics.peakInFlight = std::max(m_statistics.peakInFlight, m_inFlight);
    if (m_statistics.workerCount == 0) {
        lock.unlock();
        this->runJob(std::move(job));
        return !this->isCanceled();
    }
    lock.unlock();
    m_changed.notify_all();
    return true;
}

void PreviewMeshPipeline::runWorker()
{
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            while (m_jobs.empty() && m_accepting && !this->isCanceled())
                m_changed.wait_for(lock, std::chrono::milliseconds(20));
            if (this->isCanceled()) {
                m_inFlight -= m_jobs.size();
                m_jobs.clear();
                m_changed.notify_all();
                return;
            }
            if (m_jobs.empty())
                return;
            job = std::move(m_jobs.front());
            m_jobs.pop_front();
        }
        this->runJob(std::move(job));
    }
}

void PreviewMeshPipeline::runJob(Job job)
{
    const IsCanceled canceled = [this] { return this->isCanceled(); };
    bool active = false;
    bool completed = false;
    Clock::time_point start;
    try {
        if (!canceled()) {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                ++m_active;
                active = true;
                m_statistics.peakActive = std::max(m_statistics.peakActive, m_active);
            }
            start = Clock::now();
            MeshPreview preview = job(canceled);
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_statistics.computeMs += elapsedMs(start);
                --m_active;
                active = false;
            }
            if (!canceled()) {
                completed = !m_publish || m_publish(std::move(preview), canceled);
                if (!completed)
                    this->cancel();
            }
        }
    }
    catch (...) {
        if (active) {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_statistics.computeMs += elapsedMs(start);
            --m_active;
        }
        this->recordFailure(std::current_exception());
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        --m_inFlight;
        if (completed)
            ++m_statistics.completed;
    }
    m_changed.notify_all();
}

void PreviewMeshPipeline::recordFailure(std::exception_ptr error)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_error)
            m_error = error;
    }
    this->cancel();
}

void PreviewMeshPipeline::join()
{
    for (std::thread& thread : m_threads) {
        if (thread.joinable())
            thread.join();
    }
    // Also join active submit calls: a synchronous producer or a producer waiting
    // for capacity must finish its final accesses before destruction can return.
    std::unique_lock<std::mutex> lock(m_mutex);
    m_changed.wait(lock, [this] { return m_submitting == 0
            && (m_statistics.workerCount != 0 || m_inFlight == 0); });
}

bool PreviewMeshPipeline::finish()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_accepting = false;
    }
    m_changed.notify_all();
    this->join();
    std::exception_ptr error;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        error = m_error;
    }
    if (error)
        std::rethrow_exception(error);
    return !this->isCanceled();
}

PreviewMeshPipeline::Statistics PreviewMeshPipeline::statistics() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_statistics;
}

} // namespace Mayo
