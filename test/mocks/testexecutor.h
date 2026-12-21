// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_TEST_MOCKS_TESTEXECUTOR_H
#define BITCOIN_QML_TEST_MOCKS_TESTEXECUTOR_H

#include <qml/executor.h>
#include <qml/guithread.h>
#include <qml/uiservices.h>

#include <QCoreApplication>
#include <QEvent>
#include <QEventLoop>
#include <QThread>

#include <atomic>
#include <memory>
#include <thread>

namespace testutil {

inline void StopAndJoinExecutor(execution::Executor& executor)
{
    if (auto* app = QCoreApplication::instance(); app && QThread::currentThread() == app->thread()) {
        std::atomic_bool done{false};
        std::thread joiner([&] {
            executor.stopAndJoin();
            done.store(true);
        });
        while (!done.load()) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        }
        joiner.join();
    } else {
        executor.stopAndJoin();
    }
}

struct OwnedExecutor {
    execution::Executor executor{execution::Executor::Config{}};

    OwnedExecutor() = default;
    ~OwnedExecutor() { StopAndJoinExecutor(executor); }
    OwnedExecutor(const OwnedExecutor&) = delete;
    OwnedExecutor& operator=(const OwnedExecutor&) = delete;

    std::shared_ptr<execution::WorkerQueue> makeUtilityQueue()
    {
        return std::make_shared<execution::WorkerQueue>(executor.makeQueue(execution::WorkerKind::Control));
    }
};

struct OwnedUiServices {
    execution::Executor executor{execution::Executor::Config{}};
    UiServices ui_services{UiServices::Callbacks{
        guithread::QueuedPost(),
        std::make_shared<execution::WorkerQueue>(executor.makeQueue(execution::WorkerKind::Control)),
        std::make_shared<execution::WorkerQueue>(executor.makeQueue(execution::WorkerKind::Control)),
    }};

    OwnedUiServices() = default;
    ~OwnedUiServices()
    {
        ui_services.close();
        StopAndJoinExecutor(executor);
    }
    OwnedUiServices(const OwnedUiServices&) = delete;
    OwnedUiServices& operator=(const OwnedUiServices&) = delete;
};

} // namespace testutil

#endif // BITCOIN_QML_TEST_MOCKS_TESTEXECUTOR_H
