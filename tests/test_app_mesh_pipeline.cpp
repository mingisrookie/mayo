/****************************************************************************
** Copyright (c) 2026, Mayo contributors
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#include "test_app.h"

#include "../src/app/brep_meshing.h"
#include "../src/app/preview_mesh_pipeline.h"
#include "../src/app/progressive_mesh.h"

#include <BRepBuilderAPI_Copy.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeSphere.hxx>
#include <BRep_Tool.hxx>
#include <Poly_Triangulation.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace Mayo {
namespace {

constexpr auto Watchdog = std::chrono::seconds(5);

MeshPreview marker(std::uint64_t id)
{
    MeshPreview preview;
    preview.productId = id;
    return preview;
}

// These barriers control scheduling, not elapsed performance. No fixture sleep
// or artificial CAD work is used to claim concurrency or first-frame speed.
struct JobBarrier {
    std::mutex mutex;
    std::condition_variable changed;
    std::size_t entered = 0;
    std::size_t exited = 0;
    std::size_t submitted = 0;
    bool released = false;

    MeshPreview run(std::uint64_t id, const PreviewMeshPipeline::IsCanceled& canceled)
    {
        std::unique_lock<std::mutex> lock(mutex);
        ++entered;
        changed.notify_all();
        const bool woke = changed.wait_for(lock, Watchdog, [&] { return released || canceled(); });
        ++exited;
        changed.notify_all();
        if (!woke)
            throw std::runtime_error("Mesh job barrier watchdog expired");
        return marker(id);
    }

    bool waitFor(std::size_t JobBarrier::* member, std::size_t count)
    {
        std::unique_lock<std::mutex> lock(mutex);
        return changed.wait_for(lock, Watchdog, [&] { return this->*member >= count; });
    }

    void noteSubmitted()
    {
        std::lock_guard<std::mutex> lock(mutex);
        ++submitted;
        changed.notify_all();
    }

    void release()
    {
        std::lock_guard<std::mutex> lock(mutex);
        released = true;
        changed.notify_all();
    }
};

bool awaitCancellation(const PreviewMeshPipeline::IsCanceled& canceled)
{
    const auto deadline = std::chrono::steady_clock::now() + Watchdog;
    while (!canceled() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    return canceled();
}

} // namespace

void TestApp::PreviewMeshPipeline_overlapAndBounds_test()
{
    JobBarrier barrier;
    std::mutex publishedMutex;
    std::vector<std::uint64_t> published;
    PreviewMeshPipeline pipeline(2, 3,
            [&](MeshPreview&& preview, const PreviewMeshPipeline::IsCanceled&) {
                std::lock_guard<std::mutex> lock(publishedMutex);
                published.push_back(preview.productId);
                return true;
            });
    auto producer = std::async(std::launch::async, [&] {
        for (std::uint64_t id = 1; id <= 8; ++id) {
            if (!pipeline.submit([&, id](const PreviewMeshPipeline::IsCanceled& canceled) {
                    return barrier.run(id, canceled);
                }))
                return false;
            barrier.noteSubmitted();
        }
        return true;
    });

    // Two jobs have entered compute concurrently, while the producer has also
    // admitted a third. It cannot require one mesh to finish before converting
    // and submitting the following product.
    const bool overlapped = barrier.waitFor(&JobBarrier::entered, 2);
    const bool filled = barrier.waitFor(&JobBarrier::submitted, 3);
    const auto held = pipeline.statistics();
    barrier.release();
    const bool acceptedAll = producer.get();
    const bool finished = pipeline.finish();
    const auto statistics = pipeline.statistics();

    QVERIFY(overlapped);
    QVERIFY(filled);
    QVERIFY(acceptedAll);
    QVERIFY(finished);
    QCOMPARE(held.peakActive, std::size_t(2));
    QCOMPARE(held.peakInFlight, std::size_t(3));
    QCOMPARE(statistics.workerCount, std::size_t(2));
    QCOMPARE(statistics.maxInFlight, std::size_t(3));
    QCOMPARE(statistics.peakActive, std::size_t(2));
    QCOMPARE(statistics.peakInFlight, std::size_t(3));
    QCOMPARE(statistics.accepted, std::size_t(8));
    QCOMPARE(statistics.completed, std::size_t(8));
    QCOMPARE(barrier.exited, std::size_t(8));
    std::sort(published.begin(), published.end());
    const std::vector<std::uint64_t> expected{1, 2, 3, 4, 5, 6, 7, 8};
    QVERIFY(published == expected);
    QVERIFY(!pipeline.submit([](const PreviewMeshPipeline::IsCanceled&) { return marker(9); }));
}

void TestApp::PreviewMeshPipeline_cancelJoins_test()
{
    JobBarrier barrier;
    std::atomic<int> published{0};
    PreviewMeshPipeline pipeline(2, 3,
            [&](MeshPreview&&, const PreviewMeshPipeline::IsCanceled&) {
                ++published;
                return true;
            });
    bool firstThreeAccepted = true;
    for (std::uint64_t id = 1; id <= 3; ++id) {
        firstThreeAccepted = pipeline.submit([&, id](const PreviewMeshPipeline::IsCanceled& canceled) {
            return barrier.run(id, canceled);
        }) && firstThreeAccepted;
    }
    const bool computing = barrier.waitFor(&JobBarrier::entered, 2);
    std::promise<void> producerEntered;
    auto producerStarted = producerEntered.get_future();
    auto producer = std::async(std::launch::async, [&] {
        producerEntered.set_value();
        return pipeline.submit([&](const PreviewMeshPipeline::IsCanceled& canceled) {
            return barrier.run(4, canceled);
        });
    });
    const bool producerRunning = producerStarted.wait_for(Watchdog) == std::future_status::ready;
    pipeline.cancel();
    barrier.release();
    const bool fourthAccepted = producer.get();
    const bool finished = pipeline.finish();

    QVERIFY(firstThreeAccepted);
    QVERIFY(computing);
    QVERIFY(producerRunning);
    QVERIFY(!fourthAccepted); // Cancellation also releases admission backpressure.
    QVERIFY(!finished);
    QCOMPARE(barrier.entered, std::size_t(2)); // The queued third job was discarded.
    QCOMPARE(barrier.exited, std::size_t(2));
    QCOMPARE(published.load(), 0);
    QCOMPARE(pipeline.statistics().completed, std::size_t(0));
    QVERIFY(!pipeline.submit([](const PreviewMeshPipeline::IsCanceled&) { return marker(5); }));
}

void TestApp::PreviewMeshPipeline_exceptionJoins_test_data()
{
    QTest::addColumn<bool>("publishThrows");
    QTest::newRow("compute exception") << false;
    QTest::newRow("publication exception") << true;
}

void TestApp::PreviewMeshPipeline_cancelBlockedPublication_test()
{
    std::atomic<bool> externalCanceled{false};
    std::atomic<bool> publicationExited{false};
    std::atomic<bool> publicationSawCancellation{false};
    std::promise<void> publicationEntered;
    auto publicationStarted = publicationEntered.get_future();
    PreviewMeshPipeline pipeline(1, 1,
            [&](MeshPreview&&, const PreviewMeshPipeline::IsCanceled& canceled) {
                publicationEntered.set_value();
                publicationSawCancellation = awaitCancellation(canceled);
                publicationExited = true;
                return !publicationSawCancellation.load();
            }, [&] { return externalCanceled.load(); });
    const bool firstAccepted = pipeline.submit([](const PreviewMeshPipeline::IsCanceled&) { return marker(1); });
    const bool publishing = publicationStarted.wait_for(Watchdog) == std::future_status::ready;
    std::promise<void> producerEntered;
    auto producerStarted = producerEntered.get_future();
    auto producer = std::async(std::launch::async, [&] {
        producerEntered.set_value();
        return pipeline.submit([](const PreviewMeshPipeline::IsCanceled&) { return marker(2); });
    });
    const bool producerRunning = producerStarted.wait_for(Watchdog) == std::future_status::ready;
    // This follows the loader's external cancellation path, including a worker
    // waiting to publish into a full UI queue and a producer waiting for space.
    externalCanceled = true;
    const bool secondAccepted = producer.get();
    const bool finished = pipeline.finish();
    QVERIFY(firstAccepted);
    QVERIFY(publishing);
    QVERIFY(producerRunning);
    QVERIFY(!secondAccepted);
    QVERIFY(!finished);
    QVERIFY(publicationSawCancellation.load());
    QVERIFY(publicationExited.load());
    QCOMPARE(pipeline.statistics().peakInFlight, std::size_t(1));
    QCOMPARE(pipeline.statistics().completed, std::size_t(0));
}

void TestApp::PreviewMeshPipeline_exceptionJoins_test()
{
    QFETCH(bool, publishThrows);
    std::promise<void> companionEntered;
    auto companionStarted = companionEntered.get_future().share();
    std::atomic<bool> companionExited{false};
    std::atomic<bool> companionSawCancellation{false};
    PreviewMeshPipeline pipeline(2, 2,
            [&](MeshPreview&&, const PreviewMeshPipeline::IsCanceled&) -> bool {
                if (publishThrows)
                    throw std::runtime_error("expected publication failure");
                return true;
            });
    const bool companionAccepted = pipeline.submit([&](const PreviewMeshPipeline::IsCanceled& canceled) {
        companionEntered.set_value();
        companionSawCancellation = awaitCancellation(canceled);
        companionExited = true;
        return marker(1);
    });
    const bool failureAccepted = pipeline.submit([&](const PreviewMeshPipeline::IsCanceled&) {
        if (companionStarted.wait_for(Watchdog) != std::future_status::ready)
            throw std::runtime_error("Companion mesh worker did not start");
        if (!publishThrows)
            throw std::runtime_error("expected compute failure");
        return marker(2);
    });
    std::string failure;
    try {
        pipeline.finish();
    }
    catch (const std::runtime_error& error) {
        failure = error.what();
    }

    QVERIFY(companionAccepted);
    QVERIFY(failureAccepted);
    QCOMPARE(failure, std::string(publishThrows ? "expected publication failure" : "expected compute failure"));
    QVERIFY(companionSawCancellation.load());
    QVERIFY(companionExited.load()); // finish() rethrows only after the other job has exited.
    QCOMPARE(pipeline.statistics().completed, std::size_t(0));
}

void TestApp::PreviewMeshPipeline_publishReject_test()
{
    int published = 0;
    PreviewMeshPipeline pipeline(1, 1,
            [&](MeshPreview&&, const PreviewMeshPipeline::IsCanceled&) {
                ++published;
                return false;
            });
    const bool accepted = pipeline.submit([](const PreviewMeshPipeline::IsCanceled&) { return marker(1); });
    const bool finished = pipeline.finish();
    QVERIFY(accepted);
    QVERIFY(!finished);
    QCOMPARE(published, 1);
    QCOMPARE(pipeline.statistics().completed, std::size_t(0));
}

void TestApp::PreviewMeshPipeline_destructorJoins_test_data()
{
    QTest::addColumn<int>("workers");
    QTest::newRow("background worker") << 1;
    QTest::newRow("synchronous submit from producer thread") << 0;
}

void TestApp::PreviewMeshPipeline_destructorJoins_test()
{
    QFETCH(int, workers);
    std::promise<void> entered;
    auto started = entered.get_future();
    std::atomic<bool> exited{false};
    std::atomic<bool> observedCancellation{false};
    std::atomic<int> published{0};
    std::future<bool> producer;
    bool computing = false;
    {
        PreviewMeshPipeline pipeline(std::size_t(workers), 1,
                [&](MeshPreview&&, const PreviewMeshPipeline::IsCanceled&) {
                    ++published;
                    return true;
                });
        producer = std::async(std::launch::async, [&] {
            return pipeline.submit([&](const PreviewMeshPipeline::IsCanceled& canceled) {
                entered.set_value();
                observedCancellation = awaitCancellation(canceled);
                exited = true;
                return marker(1);
            });
        });
        computing = started.wait_for(Watchdog) == std::future_status::ready;
        // No explicit finish/cancel: destruction must cancel and join both a
        // background worker and an in-progress zero-worker submit call.
    }
    const bool submitted = producer.get();
    QVERIFY(computing);
    QVERIFY(exited.load());
    QVERIFY(observedCancellation.load());
    QCOMPARE(published.load(), 0);
    QCOMPARE(submitted, workers != 0);
}

void TestApp::PreviewMeshPipeline_cancelDuringMeshing_test()
{
#if OCC_VERSION_HEX < 0x070500
    QSKIP("Cancellable OCCT mesh progress requires OCCT 7.5+");
#endif
    std::promise<void> mesherEntered;
    auto started = mesherEntered.get_future();
    std::mutex mutex;
    std::condition_variable changed;
    bool releaseUserBreak = false;
    std::atomic<bool> entered{false};
    std::atomic<bool> observedCancellation{false};
    std::atomic<bool> mesherExited{false};
    std::atomic<int> published{0};
    PreviewMeshPipeline pipeline(1, 1,
            [&](MeshPreview&&, const PreviewMeshPipeline::IsCanceled&) {
                ++published;
                return true;
            });
    const TopoDS_Shape shape = BRepPrimAPI_MakeSphere(35.);
    auto parameters = BRepMeshingUtils::parameters(shape, {});
    parameters.InParallel = false;
    const bool accepted = pipeline.submit([&, shape, parameters](const PreviewMeshPipeline::IsCanceled& canceled) {
        // This callback is passed directly to the OCCT mesh progress indicator:
        // the main thread cancels after a real mesher UserBreak() is reached.
        BRepMeshingUtils::compute(shape, parameters, nullptr, [&] {
            if (!entered.exchange(true))
                mesherEntered.set_value();
            std::unique_lock<std::mutex> lock(mutex);
            if (!changed.wait_for(lock, Watchdog, [&] { return releaseUserBreak; }))
                throw std::runtime_error("Mesher cancellation watchdog expired");
            const bool stopped = canceled();
            observedCancellation = observedCancellation || stopped;
            return stopped;
        });
        mesherExited = true;
        return marker(1);
    });
    const bool insideMesher = started.wait_for(Watchdog) == std::future_status::ready;
    pipeline.cancel();
    {
        std::lock_guard<std::mutex> lock(mutex);
        releaseUserBreak = true;
        changed.notify_all();
    }
    const bool finished = pipeline.finish();
    QVERIFY(accepted);
    QVERIFY(insideMesher);
    QVERIFY(observedCancellation.load());
    QVERIFY(mesherExited.load());
    QVERIFY(!finished);
    QCOMPARE(published.load(), 0);
}

void TestApp::PreviewMeshPipeline_meshSnapshots_test()
{
    const TopoDS_Shape source = BRepPrimAPI_MakeBox(7., 11., 17.);
    std::mutex mutex;
    std::vector<MeshPreview> previews;
    PreviewMeshPipeline pipeline(2, 2,
            [&](MeshPreview&& preview, const PreviewMeshPipeline::IsCanceled&) {
                std::lock_guard<std::mutex> lock(mutex);
                previews.push_back(std::move(preview));
                return true;
            });
    bool accepted = true;
    for (std::uint64_t id = 1; id <= 2; ++id) {
        const TopoDS_Shape detached = BRepBuilderAPI_Copy(source, true, true).Shape();
        accepted = pipeline.submit([detached, id](const PreviewMeshPipeline::IsCanceled& canceled) {
            gp_Trsf transform;
            transform.SetTranslation(gp_Vec(100. * id, 20. * id, 0.));
            const std::vector<TopLoc_Location> instances{TopLoc_Location(transform)};
            MeshPreview preview = ProgressiveMesh::computeDetached(detached, instances, nullptr, canceled, false);
            preview.productId = id;
            return preview;
        }) && accepted;
    }
    const bool finished = pipeline.finish();
    QVERIFY(accepted);
    QVERIFY(finished);
    QCOMPARE(previews.size(), std::size_t(2));
    for (const MeshPreview& preview : previews) {
        QCOMPARE(preview.triangleCount, std::size_t(12));
        QCOMPARE(preview.instances.size(), std::size_t(1));
        for (TopExp_Explorer it(preview.shape, TopAbs_FACE); it.More(); it.Next()) {
            const auto face = TopoDS::Face(it.Current());
            QVERIFY(BRep_Tool::Surface(face).IsNull());
            TopLoc_Location location;
            const auto triangulation = BRep_Tool::Triangulation(face, location);
            QVERIFY(triangulation && triangulation->HasNormals());
        }
    }
    for (TopExp_Explorer it(source, TopAbs_FACE); it.More(); it.Next()) {
        TopLoc_Location location;
        QVERIFY(BRep_Tool::Triangulation(TopoDS::Face(it.Current()), location).IsNull());
    }
}

void TestApp::PreviewMeshPipeline_synchronous_test()
{
    const auto owner = std::this_thread::get_id();
    bool sameThread = true;
    std::vector<std::uint64_t> published;
    PreviewMeshPipeline pipeline(0, 2,
            [&](MeshPreview&& preview, const PreviewMeshPipeline::IsCanceled&) {
                sameThread = sameThread && std::this_thread::get_id() == owner;
                published.push_back(preview.productId);
                return true;
            });
    for (std::uint64_t id = 1; id <= 3; ++id) {
        QVERIFY(pipeline.submit([&, id](const PreviewMeshPipeline::IsCanceled&) {
            sameThread = sameThread && std::this_thread::get_id() == owner;
            return marker(id);
        }));
        QCOMPARE(published.size(), std::size_t(id)); // Publication completed before submit returned.
    }
    QVERIFY(pipeline.finish());
    QVERIFY(sameThread);
    const auto statistics = pipeline.statistics();
    QCOMPARE(statistics.workerCount, std::size_t(0));
    QCOMPARE(statistics.peakActive, std::size_t(1));
    QCOMPARE(statistics.peakInFlight, std::size_t(1));
    QCOMPARE(statistics.accepted, std::size_t(3));
    QCOMPARE(statistics.completed, std::size_t(3));
}

} // namespace Mayo
