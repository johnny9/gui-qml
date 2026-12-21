// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_STARTUPEFFECTS_H
#define BITCOIN_QML_STARTUPEFFECTS_H

#include <qml/executor.h>
#include <qml/guithread.h>

#include <QCoreApplication>
#include <QEvent>
#include <QEventLoop>
#include <QMetaObject>
#include <QPointer>

#include <exception>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>

namespace startup {

/** Drive a pre-main-window startup step off-GUI while the event loop continues
 * to process window, dialog, and quit events. Never used by model getters,
 * actions, or destructors. */
template <typename Work>
auto Run(execution::WorkerQueue* core, Work work, guithread::Post post = {})
{
    using Value = std::invoke_result_t<Work>;
    if (!core) throw std::invalid_argument{"Startup execution services are unavailable"};
    QEventLoop phase;
    const QPointer<QEventLoop> observer{&phase};
    struct Outcome {
        std::mutex mutex;
        bool ready{false};
        std::optional<Value> value;
        std::exception_ptr error;
    };
    auto outcome = std::make_shared<Outcome>();
    auto reliable_post = guithread::ReliablePost(post ? std::move(post) : guithread::QueuedPost());
    auto task = std::make_shared<Work>(std::move(work));
    const bool accepted = core->post([outcome, reliable_post = std::move(reliable_post), observer,
                                      task = std::move(task)]() mutable {
        std::optional<Value> value;
        std::exception_ptr error;
        try {
            value.emplace((*task)());
        } catch (...) {
            error = std::current_exception();
        }
        task.reset();
        {
            std::lock_guard lock{outcome->mutex};
            outcome->value = std::move(value);
            outcome->error = std::move(error);
            outcome->ready = true;
        }
        reliable_post([observer] { if (observer) observer->quit(); });
    });
    if (!accepted) throw std::runtime_error{"Startup work could not be queued"};
    for (;;) {
        {
            std::lock_guard lock{outcome->mutex};
            if (outcome->ready) {
                if (outcome->error) std::rethrow_exception(outcome->error);
                if (!outcome->value) throw std::runtime_error{"Startup work has no outcome"};
                return std::move(*outcome->value);
            }
        }
        phase.exec();
    }
}

/** Application shutdown helper: stops worker threads and disposes native Core
 * interfaces off-GUI while pumping pending Qt events. */
template <typename Dispose, typename StopWorkers>
void DrainThenClose(Dispose dispose, StopWorkers stop_workers)
{
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    guithread::FlushCleanups();

    QEventLoop loop;
    bool finished{false};
    std::exception_ptr failure;
    std::thread joiner{[stop_workers = std::move(stop_workers), dispose = std::move(dispose),
                        &loop, &finished, &failure]() mutable {
        try {
            stop_workers();
            dispose();
        } catch (...) {
            failure = std::current_exception();
        }
        QMetaObject::invokeMethod(&loop, [&loop, &finished] {
            finished = true;
            loop.quit();
        }, Qt::QueuedConnection);
    }};
    while (!finished) loop.exec();
    joiner.join();
    if (failure) std::rethrow_exception(failure);
}

} // namespace startup

#endif // BITCOIN_QML_STARTUPEFFECTS_H
