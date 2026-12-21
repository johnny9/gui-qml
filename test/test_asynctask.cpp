// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/asynctask.h>
#include <test/mocks/manualexecutor.h>
#include <test/qt_test_registry.h>

#include <QtTest/QtTest>

#include <atomic>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

class AsyncTaskTests : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void tryRunRefusesWhileBusyAndCommitsAcrossClose()
    {
        ManualExecutor env;
        auto queue = std::make_shared<execution::WorkerQueue>(env.executor().makeQueue(execution::WorkerKind::Pool));
        int busy_changes{0};
        execution::AsyncTask task{queue, [&] { ++busy_changes; }, env.post()};

        std::atomic_int ran{0};
        int delivered{0};
        QVERIFY(!task.busy());
        QVERIFY(task.tryRun(
            [&] {
                ++ran;
                return 42;
            },
            [&](int value) { delivered = value; }));
        QVERIFY(task.busy());
        QCOMPARE(busy_changes, 1);

        // Busy task refuses a second tryRun and also refuses replace/refresh.
        QVERIFY(!task.tryRun([] { return 99; }, [](int) {}));
        QVERIFY(!task.replace([] { return 99; }, [](int) {}));
        QVERIFY(!task.refresh([] { return 99; }, [](int) {}));

        // Closing suppresses the GUI callback, but already-accepted tryRun work MUST still execute.
        task.close();
        QVERIFY(!task.busy());
        QCOMPARE(busy_changes, 2);

        env.drain();
        env.publishAll();
        QCOMPARE(ran.load(), 1);
        QCOMPARE(delivered, 0);
    }

    void replaceDiscardsInFlightAndCoalescesToLatestWithCancel()
    {
        ManualExecutor env;
        auto queue = std::make_shared<execution::WorkerQueue>(env.executor().makeQueue(execution::WorkerKind::Priority));
        int busy_changes{0};
        execution::AsyncTask task{queue, [&] { ++busy_changes; }, env.post()};

        std::vector<int> executed;
        std::vector<int> delivered;
        bool first_saw_cancel{false};

        QVERIFY(task.replace(
            [&](const std::atomic_bool& cancelled) {
                executed.push_back(1);
                first_saw_cancel = cancelled.load();
                return 1;
            },
            [&](int v) { delivered.push_back(v); }));
        QVERIFY(task.busy());
        QCOMPARE(busy_changes, 1);

        // While #1 is queued, #2 and #3 arrive: #1 is discarded & cancelled, #2 is overwritten by #3.
        QVERIFY(task.replace([&] { executed.push_back(2); return 2; }, [&](int v) { delivered.push_back(v); }));
        QVERIFY(task.replace([&] { executed.push_back(3); return 3; }, [&](int v) { delivered.push_back(v); }));
        QVERIFY(task.busy());
        QCOMPARE(busy_changes, 1); // Zero flicker!

        // Step worker for #1: since it was non-committed and cancelled before starting, #1 is skipped.
        QVERIFY(env.step(*queue));
        QVERIFY(executed.empty());
        QVERIFY(env.publishNext()); // Launches #3, busy stays true!
        QVERIFY(task.busy());
        QCOMPARE(busy_changes, 1);

        QVERIFY(env.step(*queue));
        QCOMPARE(executed, (std::vector<int>{3}));
        QVERIFY(env.publishNext());
        QCOMPARE(delivered, (std::vector<int>{3}));
        QVERIFY(!task.busy());
        QCOMPARE(busy_changes, 2);
        QVERIFY(!first_saw_cancel);
    }

    void refreshPublishesActiveRunThenRunsOneFollowUp()
    {
        ManualExecutor env;
        auto queue = std::make_shared<execution::WorkerQueue>(env.executor().makeQueue(execution::WorkerKind::Node));
        int busy_changes{0};
        execution::AsyncTask task{queue, [&] { ++busy_changes; }, env.post()};

        std::vector<int> executed;
        std::vector<int> delivered;
        QVERIFY(task.refresh([&] { executed.push_back(1); return 1; }, [&](int v) { delivered.push_back(v); }));
        QVERIFY(task.refresh([&] { executed.push_back(2); return 2; }, [&](int v) { delivered.push_back(v); }));
        QVERIFY(task.refresh([&] { executed.push_back(3); return 3; }, [&](int v) { delivered.push_back(v); }));

        // #1 still executes and publishes; #2 is coalesced into #3; busy never flickers.
        QVERIFY(env.step(*queue));
        QVERIFY(env.publishNext());
        QCOMPARE(delivered, (std::vector<int>{1}));
        QVERIFY(task.busy());
        QCOMPARE(busy_changes, 1);

        QVERIFY(env.step(*queue));
        QVERIFY(env.publishNext());
        QCOMPARE(executed, (std::vector<int>{1, 3}));
        QCOMPARE(delivered, (std::vector<int>{1, 3}));
        QVERIFY(!task.busy());
        QCOMPARE(busy_changes, 2);
    }

    void mixedReplaceAndRefreshPreservesDiscardedState()
    {
        ManualExecutor env;
        auto queue = std::make_shared<execution::WorkerQueue>(env.executor().makeQueue(execution::WorkerKind::Priority));
        execution::AsyncTask task{queue, {}, env.post()};

        std::vector<int> delivered;
        // Start #1 via refresh, then #2 via replace (discards #1), then #3 via refresh:
        // #1 MUST remain discarded even though #3 was a refresh!
        QVERIFY(task.refresh([] { return 1; }, [&](int v) { delivered.push_back(v); }));
        // Run #1 on worker before replace arrives so #1 actually finishes work and tests GUI discard.
        QVERIFY(env.step(*queue));
        QVERIFY(task.replace([] { return 2; }, [&](int v) { delivered.push_back(v); }));
        QVERIFY(task.refresh([] { return 3; }, [&](int v) { delivered.push_back(v); }));

        QVERIFY(env.publishNext()); // #1 completes on GUI: MUST be dropped; #3 launches.
        QVERIFY(delivered.empty());
        QVERIFY(env.step(*queue));
        QVERIFY(env.publishNext());
        QCOMPARE(delivered, (std::vector<int>{3}));
    }

    void chainedTryRunInsideOnDoneRunsOnceWithoutBusyFlicker()
    {
        ManualExecutor env;
        auto queue = std::make_shared<execution::WorkerQueue>(env.executor().makeQueue(execution::WorkerKind::Pool));
        int busy_changes{0};
        execution::AsyncTask task{queue, [&] { ++busy_changes; }, env.post()};

        std::vector<int> delivered;
        bool chained_accepted{false};
        QVERIFY(task.tryRun(
            [] { return 10; },
            [&](int v) {
                delivered.push_back(v);
                chained_accepted = task.tryRun(
                    [] { return 20; },
                    [&](int v2) { delivered.push_back(v2); });
            }));
        QCOMPARE(busy_changes, 1);

        QVERIFY(env.step(*queue));
        QVERIFY(env.publishNext());
        QVERIFY(chained_accepted);
        QCOMPARE(delivered, (std::vector<int>{10}));
        QVERIFY(task.busy());
        QCOMPARE(busy_changes, 1); // Zero false flicker between chained tryRuns!

        QVERIFY(env.step(*queue));
        QVERIFY(env.publishNext());
        QCOMPARE(delivered, (std::vector<int>{10, 20}));
        QVERIFY(!task.busy());
        QCOMPARE(busy_changes, 2);
    }

    void reentrantDeleteInsideOnDoneIsSafe()
    {
        ManualExecutor env;
        auto queue = std::make_shared<execution::WorkerQueue>(env.executor().makeQueue(execution::WorkerKind::Priority));
        auto task = std::make_unique<execution::AsyncTask>(queue, [] {}, env.post());

        bool ran{false};
        QVERIFY(task->refresh(
            [] { return 7; },
            [&](int) {
                ran = true;
                task.reset();
            }));
        // Queue a follow-up that must NOT run after self-destruction inside on_done.
        QVERIFY(task->refresh([] { return 8; }, [](int) { QFAIL("must not deliver after delete"); }));

        QVERIFY(env.step(*queue));
        QVERIFY(env.publishNext());
        QVERIFY(ran);
        QVERIFY(!task);
        QVERIFY(!env.hasWork(*queue));
    }

    void inlineSynchronousDispatchChainsIterativelyWithoutStackOverflow()
    {
        auto inline_post = [](std::function<void()> fn) {
            fn();
            return true;
        };
        auto inline_gui = [](std::function<void()> fn) { fn(); };

        int busy_changes{0};
        int count{0};
        execution::AsyncTask task{inline_post, [&] { ++busy_changes; }, inline_gui};

        std::function<void()> chain;
        chain = [&] {
            ++count;
            if (count < 2000) {
                QVERIFY(task.tryRun([] {}, chain));
            }
        };
        QVERIFY(task.tryRun([] {}, chain));
        QCOMPARE(count, 2000);
        QVERIFY(!task.busy());
        QCOMPARE(busy_changes, 0); // Started & finished synchronously inside one outer pumpLaunch.
    }

    void discardClearsBusyAndErrorPropagatesForQueuedTransportRejection()
    {
        ManualExecutor env;
        auto queue = std::make_shared<execution::WorkerQueue>(env.executor().makeQueue(execution::WorkerKind::Priority));
        int busy_changes{0};
        execution::AsyncTask task{queue, [&] { ++busy_changes; }, env.post()};

        QVERIFY(task.refresh([] { return 1; }, [](int) {}));
        QVERIFY(task.busy());
        QCOMPARE(busy_changes, 1);

        // discard() with no follow-up clears busy() immediately.
        task.discard();
        QVERIFY(!task.busy());
        QCOMPARE(busy_changes, 2);

        // Re-queueing while discarded active run is still finishing restores busy().
        bool next_failed{false};
        QVERIFY(task.replace(
            [] { return 2; },
            [](int) { QFAIL("should have failed transport"); },
            [&](std::exception_ptr err) { next_failed = bool(err); }));
        QVERIFY(task.busy());
        QCOMPARE(busy_changes, 3);

        // Reject next submission so the queued follow-up fails cleanly.
        QVERIFY(env.step(*queue));
        env.rejectNext(*queue);
        QVERIFY(env.publishNext());
        QVERIFY(next_failed);
        QVERIFY(!task.busy());
        QCOMPARE(busy_changes, 4);
    }

    void moveOnlyResultAndVoidWorkSupported()
    {
        ManualExecutor env;
        auto queue = std::make_shared<execution::WorkerQueue>(env.executor().makeQueue(execution::WorkerKind::Priority));
        execution::AsyncTask task{queue, {}, env.post()};

        int got{0};
        QVERIFY(task.tryRun(
            [] { return std::make_unique<int>(123); },
            [&](std::unique_ptr<int> ptr) { got = *ptr; }));
        env.drain();
        env.publishAll();
        QCOMPARE(got, 123);

        bool void_failed{false};
        QVERIFY(task.tryRun(
            [] { throw std::runtime_error("boom"); },
            [] { QFAIL("must not succeed"); },
            [&](std::exception_ptr err) {
                try {
                    if (err) std::rethrow_exception(err);
                } catch (const std::runtime_error& e) {
                    void_failed = std::string{e.what()} == "boom";
                }
            }));
        env.drain();
        env.publishAll();
        QVERIFY(void_failed);
    }
};

BITCOINQML_REGISTER_QT_TEST(AsyncTaskTests)
#include "test_asynctask.moc"
