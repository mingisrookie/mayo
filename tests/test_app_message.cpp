/****************************************************************************
** Copyright (c) 2026, Fougue SAS <https://www.fougue.pro>
** SPDX-License-Identifier: BSD-2-Clause
****************************************************************************/

#include "test_app.h"

#include "../src/app/app_module.h"
#include "../src/base/signal.h"

#include <mutex>
#include <thread>
#include <vector>

namespace Mayo {
namespace {

// Keep the production Signal::connectSlot bridge, but defer its copied functors
// until every producer has returned and the mutable log has been cleared.
class DeferredSignalThreadHelper : public ISignalThreadHelper {
public:
    std::any getCurrentThreadContext() override { return std::this_thread::get_id(); }
    void execInThread(const std::any&, const std::function<void()>& fn) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        pending.push_back(fn);
    }
    void drain()
    {
        std::vector<std::function<void()>> callbacks;
        {
            std::lock_guard<std::mutex> lock(mutex);
            callbacks.swap(pending);
        }
        for (const auto& fn : callbacks)
            fn();
    }

private:
    std::mutex mutex;
    std::vector<std::function<void()>> pending;
};

} // namespace

void TestApp::AppModule_messageLifetime_test()
{
    QVERIFY(getGlobalSignalThreadHelper() == nullptr);
    auto app = AppModule::get();
    app->clearMessageLog();
    const std::string original(1024, 'a');
    const std::string nested(1024, 'b');
    std::vector<Messenger::Message> received;
    {
        ScopedSignalConnection reentrant = app->signalMessage.connectSlot([&](const Messenger::Message& message) {
            if (message.text == original) {
                app->clearMessageLog();
                app->emitInfo(nested);
            }
        });
        ScopedSignalConnection observer = app->signalMessage.connectSlot([&](const Messenger::Message& message) {
            received.push_back(message);
        });
        app->emitInfo(original);
    }
    QCOMPARE(received.size(), std::size_t(2));
    QCOMPARE(received[0].text, nested);
    QCOMPARE(received[1].text, original);

    received.clear();
    auto helper = std::make_unique<DeferredSignalThreadHelper>();
    auto helperPtr = helper.get();
    setGlobalSignalThreadHelper(std::move(helper));
    struct ResetHelper {
        ~ResetHelper() { setGlobalSignalThreadHelper(nullptr); }
    } reset;
    ScopedSignalConnection observer = app->signalMessage.connectSlot([&](const Messenger::Message& message) {
        received.push_back(message);
    });
    constexpr int threadCount = 4;
    constexpr int perThread = 128;
    std::vector<std::thread> producers;
    for (int thread = 0; thread < threadCount; ++thread) {
        producers.emplace_back([&, thread] {
            for (int i = 0; i < perThread; ++i)
                app->emitInfo(std::to_string(thread * perThread + i) + ":" + original);
        });
    }
    for (auto& producer : producers)
        producer.join();
    QVERIFY(received.empty());
    app->clearMessageLog();
    helperPtr->drain();
    QCOMPARE(received.size(), std::size_t(threadCount * perThread));
    std::vector<bool> found(threadCount * perThread, false);
    for (const auto& message : received) {
        QCOMPARE(message.type, MessageType::Info);
        const auto delimiter = message.text.find(':');
        QVERIFY(delimiter != std::string::npos);
        QCOMPARE(message.text.substr(delimiter + 1), original);
        const int index = std::stoi(message.text.substr(0, delimiter));
        QVERIFY(index >= 0 && index < int(found.size()));
        QVERIFY(!found[std::size_t(index)]);
        found[std::size_t(index)] = true;
    }
}

} // namespace Mayo
