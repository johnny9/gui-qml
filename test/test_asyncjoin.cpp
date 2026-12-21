// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/asyncjoin.h>
#include <qml/execution.h>
#include <qml/executor.h>
#include <qml/guithread.h>
#include <test/qt_test_registry.h>

#include <QPointer>
#include <QScopeGuard>
#include <QSemaphore>
#include <QThread>
#include <QTimer>
#include <QtTest/QtTest>

#include <atomic>
#include <memory>
#include <thread>
#include <utility>

namespace {
constexpr int TIMEOUT{5'000};
struct Gate {
    QSemaphore entered;
    QSemaphore release;
};
} // namespace

class AsyncJoinTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void threadJoinCompletesOnGui()
    {
        const auto gui_thread = QThread::currentThread();
        auto worker = std::make_shared<std::thread>([] {});
        std::atomic_bool joined_off_gui{false};
        bool joined{false};
        JoinThreadAsync([worker, gui_thread, &joined_off_gui] {
            joined_off_gui = QThread::currentThread() != gui_thread;
            worker->join();
        }, this, [&] {
            QCOMPARE(QThread::currentThread(), gui_thread);
            joined = true;
        });
        bool drained{false};
        WaitForThreadJoins(this, [&] {
            QCOMPARE(QThread::currentThread(), gui_thread);
            QVERIFY(joined);
            drained = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(drained, TIMEOUT);
        QVERIFY(joined_off_gui.load());
    }

    void finalDrainIncludesDestroyedThreadOwner()
    {
        auto gate = std::make_shared<Gate>();
        const auto release = qScopeGuard([gate] { gate->release.release(); });
        auto owner = std::make_unique<QObject>();
        auto worker = std::make_shared<std::thread>([gate] {
            gate->entered.release();
            gate->release.acquire();
        });
        bool owner_notified{false};
        JoinThreadAsync([worker] { worker->join(); }, owner.get(), [&] { owner_notified = true; });
        owner.reset();
        QTRY_VERIFY_WITH_TIMEOUT(gate->entered.available(), TIMEOUT);
        QObject receiver;
        bool all_drained{false};
        WaitForThreadJoins(&receiver, [&] { all_drained = true; });
        bool gui_progress{false};
        QTimer::singleShot(0, &receiver, [&] { gui_progress = true; });
        QTRY_VERIFY_WITH_TIMEOUT(gui_progress, TIMEOUT);
        QVERIFY(!all_drained);
        gate->release.release();
        QTRY_VERIFY_WITH_TIMEOUT(all_drained, TIMEOUT);
        QVERIFY(!owner_notified);
    }

    void finalDrainWaitsForDeferredThreadCleanup()
    {
        auto gate = std::make_shared<Gate>();
        const auto release = qScopeGuard([gate] { gate->release.release(); });
        QSemaphore cancel_gui_deadlock_watchdog;
        std::thread gui_deadlock_watchdog{[gate, &cancel_gui_deadlock_watchdog] {
            if (!cancel_gui_deadlock_watchdog.tryAcquire(1, TIMEOUT)) gate->release.release();
        }};
        const auto stop_gui_deadlock_watchdog = qScopeGuard([&] {
            cancel_gui_deadlock_watchdog.release();
            gui_deadlock_watchdog.join();
        });
        QObject receiver;
        auto worker = std::make_shared<std::thread>([gate] {
            gate->entered.release();
            gate->release.acquire();
        });
        bool joined{false};
        JoinThreadAsync([worker] { worker->join(); }, &receiver, [&] { joined = true; });
        bool all_drained{false};
        WaitForThreadJoins(&receiver, [&] { all_drained = true; });
        QTRY_VERIFY_WITH_TIMEOUT(gate->entered.available(), TIMEOUT);
        int heartbeats{0};
        QTimer timer;
        connect(&timer, &QTimer::timeout, [&] { ++heartbeats; });
        timer.start(0);
        QTRY_VERIFY_WITH_TIMEOUT(heartbeats > 2, TIMEOUT);
        QVERIFY(!joined);
        QVERIFY(!all_drained);
        gate->release.release();
        QTRY_VERIFY_WITH_TIMEOUT(joined, TIMEOUT);
        QTRY_VERIFY_WITH_TIMEOUT(all_drained, TIMEOUT);
    }

    void finalDrainIncludesDestroyedValueOwners()
    {
        auto gate = std::make_shared<Gate>();
        const auto finished = std::make_shared<std::atomic_bool>(false);
        auto executor = std::make_shared<execution::Executor>(execution::Executor::Config{});
        auto queue = std::make_unique<execution::WorkerQueue>(executor->makeQueue(execution::WorkerKind::Priority));
        const auto release = qScopeGuard([gate] { gate->release.release(); });
        QVERIFY(queue->post([gate, finished] {
            gate->entered.release();
            gate->release.acquire();
            *finished = true;
        }));
        QTRY_VERIFY_WITH_TIMEOUT(gate->entered.available(), TIMEOUT);
        queue->close();
        queue.reset();
        QObject receiver;
        bool joined{false};
        JoinThreadAsync([worker = std::move(executor)] { worker->stopAndJoin(); }, &receiver, [&] { joined = true; });
        bool drained{false};
        WaitForThreadJoins(&receiver, [&] { drained = true; });
        int heartbeats{0};
        QTimer timer;
        connect(&timer, &QTimer::timeout, [&] { ++heartbeats; });
        timer.start(0);
        QTRY_VERIFY_WITH_TIMEOUT(heartbeats > 2, TIMEOUT);
        QVERIFY(!joined);
        QVERIFY(!drained);
        gate->release.release();
        QTRY_VERIFY_WITH_TIMEOUT(drained, TIMEOUT);
        QVERIFY(joined);
        QVERIFY(finished->load());
    }

    void drainCallbacksAreQueuedAndLifetimeGuarded_data()
    {
        QTest::addColumn<bool>("bounded");
        QTest::newRow("compatibility") << false;
        QTest::newRow("bounded-group") << true;
    }

    void drainCallbacksAreQueuedAndLifetimeGuarded()
    {
        QFETCH(bool, bounded);
        using namespace execution;
        auto executor = std::make_shared<Executor>(Executor::Config{});
        auto queue = executor->makeQueue(bounded ? WorkerKind::Pool : WorkerKind::Priority);
        const auto completed = std::make_shared<std::atomic_bool>(false);
        QVERIFY(queue.post([completed] { *completed = true; }));
        QObject receiver;
        int completions{0};
        bool destroyed_receiver_called{false};
        auto destroyed_receiver = std::make_unique<QObject>();
        JoinThreadAsync([worker = std::move(executor)] { worker->stopAndJoin(); }, &receiver, [&] {
            QVERIFY(completed->load());
            QCOMPARE(completions, 0);
        });
        WaitForThreadJoins(destroyed_receiver.get(), [&] { destroyed_receiver_called = true; });
        destroyed_receiver.reset();
        const auto gui_thread = QThread::currentThread();
        WaitForThreadJoins(&receiver, [&] {
            ++completions;
            QVERIFY(completed->load());
            QCOMPARE(QThread::currentThread(), gui_thread);
        });
        QCOMPARE(completions, 0);
        QTRY_COMPARE_WITH_TIMEOUT(completions, 1, TIMEOUT);
        WaitForThreadJoins(&receiver, [&] { ++completions; });
        QCOMPARE(completions, 1);
        destroyed_receiver = std::make_unique<QObject>();
        WaitForThreadJoins(destroyed_receiver.get(), [&] { destroyed_receiver_called = true; });
        destroyed_receiver.reset();
        QTRY_COMPARE_WITH_TIMEOUT(completions, 2, TIMEOUT);
        QVERIFY(!destroyed_receiver_called);
    }

    void groupedDrainWaitsForIndependentCoreAndOwnedTask()
    {
        using namespace execution;
        auto executor = std::make_shared<Executor>(Executor::Config{});
        auto core = executor->makeQueue(WorkerKind::Pool);
        auto utility = executor->makeQueue(WorkerKind::Priority);
        const auto gate = std::make_shared<Gate>();
        const auto unblock = qScopeGuard([gate] { gate->release.release(); });
        const auto consumed = std::make_shared<std::atomic_int>(0);
        QVERIFY(core.post([gate, consumed] {
            gate->entered.release();
            gate->release.acquire();
            *consumed = 17;
        }));
        QVERIFY(gate->entered.tryAcquire(1, TIMEOUT));
        const auto post = guithread::QueuedPost();
        QObject receiver;
        const auto completions = std::make_shared<int>(0);
        QVERIFY(utility.post([post, view = QPointer<QObject>{&receiver}, completions] {
            post([view, completions] { if (view) ++*completions; });
        }));
        bool drained{false};
        JoinThreadAsync([worker = std::move(executor)] { worker->stopAndJoin(); }, &receiver, [&] {
            QCOMPARE(consumed->load(), 17);
            QCOMPARE(*completions, 1);
            drained = true;
        });
        QTRY_COMPARE_WITH_TIMEOUT(*completions, 1, TIMEOUT);
        QCOMPARE(consumed->load(), 0);
        QVERIFY(!drained);
        gate->release.release();
        QTRY_VERIFY_WITH_TIMEOUT(drained, TIMEOUT);
    }

    void routedOwningOutcomeSurvivesDestroyedGuiOwner()
    {
        using namespace execution;
        auto executor = std::make_shared<Executor>(Executor::Config{});
        auto core = executor->makeQueue(WorkerKind::Pool);
        const auto utility = std::make_shared<WorkerQueue>(executor->makeQueue(WorkerKind::Priority));
        auto observer = std::make_unique<QObject>();
        const QPointer<QObject> view{observer.get()};
        const auto post = guithread::QueuedPost();
        const auto publications = std::make_shared<int>(0);
        auto gate = std::make_shared<Gate>();
        const auto release = qScopeGuard([gate] { gate->release.release(); });
        const auto gui = QThread::currentThread();
        struct Probe {
            QSemaphore wrote;
            std::atomic_int effects{0}, outcomes{0};
            std::atomic_bool destroyed_off_gui{false};
        };
        const auto probe = std::make_shared<Probe>();
        QVERIFY(utility->post([gate] {
            gate->entered.release();
            gate->release.acquire();
        }));
        QVERIFY(gate->entered.tryAcquire(1, TIMEOUT));
        QVERIFY(core.post([utility, probe, gui, view, post, publications] {
            auto result = std::shared_ptr<int>{new int{42}, [probe, gui](int* value) {
                probe->destroyed_off_gui = QThread::currentThread() != gui;
                delete value;
            }};
            ++probe->effects;
            utility->post([probe, gui, view, post, publications, result = std::move(result)] {
                if (*result == 42 && probe->effects == 1 && QThread::currentThread() != gui) ++probe->outcomes;
                post([view, publications] { if (view) ++*publications; });
            });
            probe->wrote.release();
        }));
        QVERIFY(probe->wrote.tryAcquire(1, TIMEOUT));
        observer.reset();
        QCOMPARE(probe->effects.load(), 1);
        QCOMPARE(probe->outcomes.load(), 0);
        QVERIFY(!probe->destroyed_off_gui);
        core.close();
        utility->close();
        QObject receiver;
        bool drained{false}, heartbeat{false};
        JoinThreadAsync([executor = std::move(executor)] { executor->stopAndJoin(); }, &receiver, [&] { drained = true; });
        QTimer::singleShot(0, &receiver, [&] { heartbeat = true; });
        QTRY_VERIFY(heartbeat);
        QVERIFY(!drained);
        gate->release.release();
        QTRY_VERIFY(drained);
        QCOMPARE(probe->outcomes.load(), 1);
        QVERIFY(probe->destroyed_off_gui);
        QCOMPARE(*publications, 0);
    }
};

BITCOINQML_REGISTER_QT_TEST(AsyncJoinTests)
#include <test_asyncjoin.moc>
