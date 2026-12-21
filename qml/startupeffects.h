// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_STARTUPEFFECTS_H
#define BITCOIN_QML_STARTUPEFFECTS_H

#include <qml/asyncjoin.h>
#include <qml/execution.h>
#include <qml/guithread.h>
#include <qml/executor.h>
#include <QCoreApplication>
#include <QEvent>
#include <QEventLoop>
#include <QPointer>
#include <exception>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>

namespace startup {
/** Drive the pre-main-window startup phase while Native owns blocking work.
 * The GUI continues to process window, dialog and quit events. An accepted
 * operation must reach its Utility outcome before borrowed startup arguments
 * can leave scope, including when a quit arrives during the phase.
 * This phase runner is never used by model getters, actions or destructors.
 */
template <typename Work>
auto Run(execution::WorkerQueue* core, execution::WorkerQueue* outcomes, Work work, guithread::Post post = {})
{
    using Value = std::invoke_result_t<Work>;
    if (!core || !outcomes) throw std::invalid_argument{"Startup execution services are unavailable"};
    QEventLoop phase;
    const QPointer<QEventLoop> observer{&phase};
    struct Outcome {
        std::mutex mutex;
        bool ready{false};
        std::optional<Value> value;
        std::exception_ptr error;
    };
    auto outcome = std::make_shared<Outcome>();
    auto notify = [post = std::move(post), fallback = guithread::QueuedPost(), observer] {
        const auto wake = [observer] { if (observer) observer->quit(); };
        // Enqueue callbacks must either retain the turn or throw; silent drops
        // violate the observer contract. A throwing primary cannot strand this
        // borrowed startup phase after its actual outcome exists.
        try { if (post) post(wake); else fallback(wake); }
        catch (...) { fallback(wake); }
    };
    auto task = std::make_shared<Work>(std::move(work));
    const bool accepted = core->post([outcomes, outcome, notify = std::move(notify), task = std::move(task)]() mutable {
        std::optional<Value> value;
        std::exception_ptr error;
        try { value.emplace((*task)()); }
        catch (...) { error = std::current_exception(); }
        task.reset();
        auto deliver = [outcome, notify = std::move(notify), value = std::move(value), error = std::move(error)]() mutable {
            {
                std::lock_guard lock{outcome->mutex};
                outcome->value = std::move(value);
                outcome->error = std::move(error);
                outcome->ready = true;
            }
            notify();
        };
        // Even if Utility refuses the transfer, the accepted result must
        // release the startup phase waiting for it on Qt.
        if (!outcomes->post(deliver)) deliver();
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
/** Application lifecycle only: interfaces outlive every producer and join. */
template <typename Dispose, typename StopWorkers>
void DrainThenClose(Dispose dispose, StopWorkers stop_workers)
{
    // Final view destruction can enqueue cleanup on a queue that is still open.
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QEventLoop loop;
    bool finished{false};
    WaitForThreadJoins(&loop, [&] { finished = true; loop.quit(); });
    while (!finished) loop.exec();
    guithread::FlushCleanups();

    // The main engine and its models are gone. Keep Qt receiving events
    // during both joins, including thread-local cleanup on either worker.
    finished = false;
    std::exception_ptr failure;
    std::thread joiner{[stop_workers = std::move(stop_workers), dispose = std::move(dispose), &loop, &finished, &failure]() mutable {
        try {
            stop_workers();
            std::thread worker{[dispose = std::move(dispose), &failure]() mutable {
                try {
                    dispose();
                } catch (...) {
                    failure = std::current_exception();
                }
            }};
            worker.join();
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
