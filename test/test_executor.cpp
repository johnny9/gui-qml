// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/execution.h>
#include <qml/executor.h>
#include <qml/guithread.h>
#include <qml/offguideleter.h>
#include <qml/outcomequeue.h>
#include <qml/snapshotquery.h>
#include <test/mocks/manualscheduler.h>
#include <test/qt_test_registry.h>

#include <QCoreApplication>
#include <QPointer>
#include <QScopeGuard>
#include <QSemaphore>
#include <QThread>
#include <QTimer>
#include <QtTest/QtTest>

#include <atomic>
#include <chrono>
#include <deque>
#include <future>
#include <latch>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace {
constexpr int TIMEOUT{5'000};
struct Gate {
    QSemaphore entered;
    QSemaphore release;
};
} // namespace

class ExecutorTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void closeDrainsInOrderAndNotifiesEarlyAndLateListeners()
    {
        using namespace execution;
        std::deque<std::function<void()>> pending;
        Executor executor{[&](Queue, UtilityWorker, std::function<void()> task) {
            pending.push_back(std::move(task));
            return true;
        }};
        auto queue = executor.makeQueue(Queue::Core);
        auto other = executor.makeQueue(Queue::Core);
        std::vector<int> order;
        const auto runNext = [&] {
            auto task = std::move(pending.front());
            pending.pop_front();
            task();
        };
        QVERIFY(queue.post([&] { order.push_back(1); }));
        QVERIFY(queue.post([&] { order.push_back(2); }));
        queue.whenDrained([&] { order.push_back(3); });
        queue.whenDrained([&] { order.push_back(4); });
        queue.close();
        queue.close();
        QVERIFY(!queue.post([&] { order.push_back(-1); }));
        QCOMPARE(pending.size(), 1U);
        runNext();
        QCOMPARE(order, (std::vector{1}));
        runNext();
        QCOMPARE(order, (std::vector{1, 2}));
        runNext();
        QCOMPARE(order, (std::vector{1, 2, 3, 4}));
        queue.whenDrained([&] { order.push_back(5); });
        runNext();
        QVERIFY(other.post([&] { order.push_back(6); }));
        runNext();
        QCOMPARE(order, (std::vector{1, 2, 3, 4, 5, 6}));
    }

    void utilityQueuesTakeTurns()
    {
        using namespace execution;
        std::deque<std::function<void()>> pending;
        Executor executor{[&](Queue, UtilityWorker, std::function<void()> task) {
            pending.push_back(std::move(task));
            return true;
        }};
        auto first = executor.makeQueue(Queue::Utility);
        auto second = executor.makeQueue(Queue::Utility);
        std::vector<int> order;
        QVERIFY(first.post([&] { order.push_back(1); }));
        QVERIFY(first.post([&] { order.push_back(3); }));
        QVERIFY(second.post([&] { order.push_back(2); }));
        while (!pending.empty()) {
            auto task = std::move(pending.front());
            pending.pop_front();
            task();
        }
        QCOMPARE(order, (std::vector{1, 2, 3}));
    }

    void customDispatchOwnsPendingWorkAfterStop()
    {
        using namespace execution;
        std::function<void()> pending;
        bool ran{};
        {
            Executor executor{[&](Queue, UtilityWorker, std::function<void()> task) {
                pending = std::move(task);
                return true;
            }};
            auto queue = executor.makeQueue(Queue::Core);
            QVERIFY(queue.post([&] { ran = true; }));
        }
        QVERIFY(!ran);
        pending();
        QVERIFY(ran);
    }

    void captureRetirementCanCloseAndPrecedesDrain()
    {
        using namespace execution;
        Executor executor{[](Queue, UtilityWorker, std::function<void()> task) {
            task();
            return true;
        }};
        auto queue = executor.makeQueue(Queue::Core);
        std::vector<int> order;
        auto capture = std::shared_ptr<void>{nullptr, [&](void*) {
            order.push_back(2);
            queue.close();
        }};
        queue.whenDrained([&] { order.push_back(3); });
        QVERIFY(queue.post([&, capture = std::move(capture)] {
            order.push_back(1);
        }));
        QCOMPARE(order, (std::vector{1, 2, 3}));
    }

    void rejectedDispatchReleasesCaptureOutsideTheQueue_data()
    {
        QTest::addColumn<bool>("throws");
        QTest::newRow("rejected") << false;
        QTest::newRow("transport-throws") << true;
    }

    void rejectedDispatchReleasesCaptureOutsideTheQueue()
    {
        QFETCH(bool, throws);
        using namespace execution;
        bool reject{true};
        Executor executor{[&](Queue, UtilityWorker, std::function<void()> task) {
            if (std::exchange(reject, false)) {
                if (throws) throw std::runtime_error("Transport unavailable");
                return false;
            }
            task();
            return true;
        }};
        auto queue = executor.makeQueue(Queue::Core);
        bool ran{false}, started{false};
        auto capture = std::shared_ptr<void>{nullptr, [&](void*) {
            started = queue.post([&] { ran = true; });
        }};
        QVERIFY(!queue.post([capture = std::move(capture)] { QFAIL("Rejected work ran"); }));
        QVERIFY(started);
        QVERIFY(ran);
    }

    void priorityRpcAndCleanupRemainIndependent()
    {
        using namespace execution;
        Executor executor{Executor::Config{}};
        auto core = executor.makeQueue(Queue::Core);
        auto idle = executor.makeQueue(Queue::Core);
        auto priority = executor.makeQueue(Queue::Priority);
        auto rpc = executor.makeQueue(Queue::Rpc);
        auto signer = executor.makeQueue(Queue::Utility, UtilityWorker::Signer);
        auto cleanup = executor.makeQueue(Queue::Utility);

        std::promise<void> release, core_started, signer_started, priority_done, rpc_done, cleanup_done, drained;
        const auto barrier = release.get_future().share();
        auto core_wait = core_started.get_future();
        auto signer_wait = signer_started.get_future();
        auto priority_wait = priority_done.get_future();
        auto rpc_wait = rpc_done.get_future();
        auto cleanup_wait = cleanup_done.get_future();
        auto drain_wait = drained.get_future();

        const bool core_posted = core.post([&] { core_started.set_value(); barrier.wait(); });
        const bool signer_posted = signer.post([&] { signer_started.set_value(); barrier.wait(); });
        const bool core_running = core_wait.wait_for(3s) == std::future_status::ready;
        const bool signer_running = signer_wait.wait_for(3s) == std::future_status::ready;
        const bool priority_posted = priority.post([&] { priority_done.set_value(); });
        const bool rpc_posted = rpc.post([&] { rpc_done.set_value(); });
        const bool cleanup_posted = cleanup.post([&] { cleanup_done.set_value(); });
        idle.whenDrained([&] { drained.set_value(); });
        idle.close();
        const bool priority_finished = priority_wait.wait_for(3s) == std::future_status::ready;
        const bool rpc_finished = rpc_wait.wait_for(3s) == std::future_status::ready;
        const bool cleanup_finished = cleanup_wait.wait_for(3s) == std::future_status::ready;
        const bool idle_finished = drain_wait.wait_for(3s) == std::future_status::ready;
        release.set_value();
        executor.stopAndJoin();

        QVERIFY(core_posted && signer_posted && priority_posted && rpc_posted && cleanup_posted);
        QVERIFY(core_running && signer_running);
        QVERIFY(priority_finished);
        QVERIFY(rpc_finished);
        QVERIFY(cleanup_finished);
        QVERIFY(idle_finished);
    }

    void nodeStrandsShareDedicatedNodeWorker()
    {
        using namespace execution;
        Executor executor{Executor::Config{}};
        std::vector<SerialQueue> queues;
        std::vector<std::thread::id> thread_ids;
        for (int i = 0; i < 12; ++i) {
            queues.push_back(executor.makeQueue(Queue::Node));
            QVERIFY(queues.back().post([&] { thread_ids.push_back(std::this_thread::get_id()); }));
        }
        executor.stopAndJoin();
        QCOMPARE(thread_ids.size(), queues.size());
        QVERIFY(thread_ids.front() != std::this_thread::get_id());
        for (const auto id : thread_ids) QVERIFY(id == thread_ids.front());
    }

    void walletStrandsRunConcurrentlyAndNeverBlockNodeControlOrCleanup()
    {
        using namespace execution;
        Executor executor{Executor::Config{}};
        auto wallet_a = executor.makeQueue(Queue::Core);
        auto wallet_b = executor.makeQueue(Queue::Core);
        auto node = executor.makeQueue(Queue::Node);
        auto priority = executor.makeQueue(Queue::Priority);
        auto rpc = executor.makeQueue(Queue::Rpc);
        auto control = executor.makeQueue(Queue::Utility, UtilityWorker::Control);
        auto io = executor.makeQueue(Queue::Utility, UtilityWorker::IO);
        auto signer = executor.makeQueue(Queue::Utility, UtilityWorker::Signer);
        auto cleanup_b = executor.makeQueue(Queue::Utility, UtilityWorker::Cleanup);
        auto idle = executor.makeQueue(Queue::Core);

        std::latch a_entered{1};
        std::latch release_a{1};
        std::latch others_done{9};
        std::atomic<std::thread::id> a_thread{}, b_thread{}, node_thread{}, priority_thread{}, rpc_thread{},
            control_thread{}, io_thread{}, signer_thread{}, drain_thread{}, cleanup_b_thread{};

        QVERIFY(wallet_a.post([&] {
            a_thread.store(std::this_thread::get_id());
            a_entered.count_down();
            release_a.wait();
        }));
        a_entered.wait();

        QVERIFY(wallet_b.post([&] {
            b_thread.store(std::this_thread::get_id());
            others_done.count_down();
        }));
        QVERIFY(node.post([&] {
            node_thread.store(std::this_thread::get_id());
            others_done.count_down();
        }));
        QVERIFY(priority.post([&] {
            priority_thread.store(std::this_thread::get_id());
            others_done.count_down();
        }));
        QVERIFY(rpc.post([&] {
            rpc_thread.store(std::this_thread::get_id());
            others_done.count_down();
        }));
        QVERIFY(control.post([&] {
            control_thread.store(std::this_thread::get_id());
            others_done.count_down();
        }));
        QVERIFY(io.post([&] {
            io_thread.store(std::this_thread::get_id());
            others_done.count_down();
        }));
        QVERIFY(signer.post([&] {
            signer_thread.store(std::this_thread::get_id());
            others_done.count_down();
        }));
        QVERIFY(cleanup_b.post([&] {
            cleanup_b_thread.store(std::this_thread::get_id());
            others_done.count_down();
        }));
        idle.whenDrained([&] {
            drain_thread.store(std::this_thread::get_id());
            others_done.count_down();
        });
        idle.close();

        // All nine other lanes/strands finish while Wallet A is still held.
        others_done.wait();
        release_a.count_down();
        executor.stopAndJoin();

        QVERIFY(a_thread.load() != b_thread.load());
        QVERIFY(node_thread.load() != a_thread.load());
        QVERIFY(node_thread.load() != b_thread.load());
        QVERIFY(priority_thread.load() != control_thread.load());
        QVERIFY(priority_thread.load() != a_thread.load());
        QVERIFY(priority_thread.load() != node_thread.load());
        QVERIFY(drain_thread.load() == control_thread.load());
        QVERIFY(control_thread.load() != a_thread.load());
        QVERIFY(control_thread.load() != node_thread.load());
        QVERIFY(rpc_thread.load() != a_thread.load());
        QVERIFY(io_thread.load() != a_thread.load());
        QVERIFY(signer_thread.load() != a_thread.load());
        QVERIFY(cleanup_b_thread.load() != a_thread.load());
    }

    void blockedWalletCleanupDoesNotBlockAnotherWalletsCleanup()
    {
        using namespace execution;
        Executor executor{Executor::Config{}};
        auto cleanup_a = executor.makeQueue(Queue::Utility, UtilityWorker::Cleanup);
        auto cleanup_b = executor.makeQueue(Queue::Utility, UtilityWorker::Cleanup);
        auto control = executor.makeQueue(Queue::Utility, UtilityWorker::Control);

        std::latch a_entered{1};
        std::latch release_a{1};
        std::latch b_and_control_done{2};
        std::atomic<std::thread::id> a_thread{}, b_thread{}, control_thread{};

        QVERIFY(cleanup_a.post([&] {
            a_thread.store(std::this_thread::get_id());
            a_entered.count_down();
            release_a.wait();
        }));
        a_entered.wait();

        QVERIFY(cleanup_b.post([&] {
            b_thread.store(std::this_thread::get_id());
            b_and_control_done.count_down();
        }));
        QVERIFY(control.post([&] {
            control_thread.store(std::this_thread::get_id());
            b_and_control_done.count_down();
        }));

        b_and_control_done.wait();
        release_a.count_down();
        executor.stopAndJoin();

        QVERIFY(a_thread.load() != b_thread.load());
        QVERIFY(control_thread.load() != a_thread.load());
        QVERIFY(control_thread.load() != b_thread.load());
    }

    void blockedFileIoDoesNotBlockControlOrWhenDrained()
    {
        using namespace execution;
        Executor executor{Executor::Config{}};
        auto io = executor.makeQueue(Queue::Utility, UtilityWorker::IO);
        auto control = executor.makeQueue(Queue::Utility, UtilityWorker::Control);
        auto idle = executor.makeQueue(Queue::Node);

        std::latch io_entered{1};
        std::latch release_io{1};
        std::latch control_done{2};
        std::atomic<std::thread::id> io_thread{}, control_thread{}, drain_thread{};

        QVERIFY(io.post([&] {
            io_thread.store(std::this_thread::get_id());
            io_entered.count_down();
            release_io.wait();
        }));
        io_entered.wait();

        QVERIFY(control.post([&] {
            control_thread.store(std::this_thread::get_id());
            control_done.count_down();
        }));
        idle.whenDrained([&] {
            drain_thread.store(std::this_thread::get_id());
            control_done.count_down();
        });
        idle.close();

        control_done.wait();
        release_io.count_down();
        executor.stopAndJoin();

        QVERIFY(io_thread.load() != control_thread.load());
        QVERIFY(drain_thread.load() == control_thread.load());
    }

    void blockingPoolReapsIdleThreadsCleanly()
    {
        using namespace execution;
        Executor executor{Executor::Config{.min_pool_threads = 1, .pool_idle_timeout = 20ms}};
        std::vector<SerialQueue> strands;
        strands.reserve(4);
        for (int i = 0; i < 4; ++i) strands.push_back(executor.makeQueue(Queue::Core));

        std::latch all_running{4};
        std::latch release{1};
        for (auto& strand : strands) {
            QVERIFY(strand.post([&] {
                all_running.count_down();
                release.wait();
            }));
        }
        all_running.wait();
        release.count_down();

        // Allow excess threads to hit idle timeout, then trigger another burst
        // so finished idle threads are reaped cleanly before stopAndJoin().
        std::this_thread::sleep_for(60ms);
        std::latch second_burst{2};
        std::latch release_second{1};
        for (int i = 0; i < 2; ++i) {
            QVERIFY(strands[size_t(i)].post([&] {
                second_burst.count_down();
                release_second.wait();
            }));
        }
        second_burst.wait();
        release_second.count_down();
        executor.stopAndJoin();
    }

    void manualSchedulerStepsAndDrainsByStrandHandle()
    {
        using namespace execution;
        ManualScheduler scheduler;
        auto alpha = scheduler.executor().makeQueue(Queue::Core);
        auto beta = scheduler.executor().makeQueue(Queue::Core);
        QVERIFY(alpha.id());
        QVERIFY(beta.id());
        QVERIFY(alpha.id() != beta.id());

        std::vector<int> ran;
        QVERIFY(alpha.post([&] { ran.push_back(1); }));
        QVERIFY(alpha.post([&] { ran.push_back(2); }));
        QVERIFY(beta.post([&] { ran.push_back(10); }));

        QVERIFY(scheduler.hasWork(alpha));
        QVERIFY(scheduler.hasWork(beta));
        QVERIFY(scheduler.step(beta));
        QCOMPARE(ran, (std::vector{10}));
        QVERIFY(!scheduler.hasWork(beta));
        QVERIFY(scheduler.hasWork(alpha));

        scheduler.drain(alpha);
        QCOMPARE(ran, (std::vector{10, 1, 2}));
        QVERIFY(scheduler.quiescent());

        scheduler.rejectNext(beta);
        QVERIFY(!beta.post([&] { ran.push_back(99); }));
        QVERIFY(alpha.post([&] { ran.push_back(3); }));
        scheduler.drain();
        QCOMPARE(ran, (std::vector{10, 1, 2, 3}));
    }

    void concurrentCloseDrainsExactlyTheAcceptedPosts()
    {
        using namespace execution;
        Executor executor{Executor::Config{}};
        auto queue = executor.makeQueue(Queue::Core);
        std::atomic<unsigned> completed{0};
        std::promise<void> started;
        auto started_wait = started.get_future();
        unsigned accepted{0};
        std::thread producer{[&] {
            while (queue.post([&] { ++completed; })) {
                if (++accepted == 1) started.set_value();
                if (accepted == 1000) break;
            }
        }};
        const bool producer_started = started_wait.wait_for(3s) == std::future_status::ready;
        queue.close();
        producer.join();
        executor.stopAndJoin();

        QVERIFY(producer_started);
        QVERIFY(!queue.post([] {}));
        QCOMPARE(completed.load(), accepted);
    }

    void refusedCoreTaskReleasesClosingOutcomeQueue()
    {
        using namespace execution;
        int deliveries{0}, drains{0};
        std::deque<std::function<void()>> utility;
        std::shared_ptr<SerialQueue> outcomes;
        Executor executor{[&](Queue queue_kind, UtilityWorker, std::function<void()> turn) {
            if (queue_kind == Queue::Core) {
                outcomes->close();
                outcomes->whenDrained([&] { ++drains; });
                return false;
            }
            utility.push_back(std::move(turn));
            return true;
        }};
        outcomes = std::make_shared<SerialQueue>(executor.makeQueue(Queue::Utility));
        auto delivery = std::make_shared<OutcomeQueue>(outcomes);
        auto core = executor.makeQueue(Queue::Core);
        const auto result = delivery->post(core, MakeTask([] {}, [&] { ++deliveries; }, {}));
        QCOMPARE(result.rejection, Rejection::Transport);
        QCOMPARE(drains, 0);
        QCOMPARE(utility.size(), size_t{1});
        auto notify = std::move(utility.front());
        utility.pop_front();
        notify();
        QCOMPARE(drains, 1);
        QCOMPARE(deliveries, 0);
        QVERIFY(utility.empty());
    }

    void shutdownRetiresAcceptedValuesOnTheirUtilityWorker()
    {
        using namespace execution;
        Executor executor{Executor::Config{}};
        auto queue = std::make_shared<SerialQueue>(executor.makeQueue(Queue::Utility));
        auto cleanup = std::make_shared<OffGuiDeleter>(queue);
        std::thread::id utility, disposed;
        QVERIFY(queue->post([&] { utility = std::this_thread::get_id(); }));
        auto hold = cleanup->hold([&] { disposed = std::this_thread::get_id(); });
        QVERIFY(hold);
        queue->close();
        QVERIFY(!cleanup->hold([] {}));
        auto core = executor.makeQueue(Queue::Core);
        QVERIFY(core.post([hold = std::move(hold)] {}));
        executor.stopAndJoin();
        QVERIFY(utility != std::thread::id{});
        QVERIFY(disposed == utility);
    }

    void stopJoinsThreadLocalDestruction()
    {
        using namespace execution;
        struct CleanupState {
            std::promise<void>& entered;
            std::future<void> release;
            ~CleanupState() { entered.set_value(); release.wait(); }
        };

        std::promise<void> entered, release;
        auto entered_wait = entered.get_future();
        Executor executor{Executor::Config{}};
        auto queue = executor.makeQueue(Queue::Core);
        QVERIFY(queue.post([&] {
            thread_local CleanupState cleanup_state{entered, release.get_future()}; // NOLINT(bitcoin-nontrivial-threadlocal): Tests thread exit.
        }));
        auto shutdown = std::async(std::launch::async, [&] { executor.stopAndJoin(); });
        const bool destructor_entered = entered_wait.wait_for(3s) == std::future_status::ready;
        const bool premature = shutdown.wait_for(0ms) == std::future_status::ready;
        release.set_value();
        shutdown.get();
        QVERIFY(destructor_entered);
        QVERIFY(!premature);
        QVERIFY(!queue.post([] {}));
    }

    void cleanupUtilityWorkerIsSeparateFromIoAndJoinedOnStop()
    {
        using namespace execution;
        std::promise<std::thread::id> cleanup_entered, io_ran;
        std::promise<void> release_cleanup;
        auto cleanup_wait = cleanup_entered.get_future();
        auto io_wait = io_ran.get_future();
        auto release_future = release_cleanup.get_future().share();

        Executor executor{Executor::Config{}};
        auto cleanup = executor.makeQueue(Queue::Utility, UtilityWorker::Cleanup);
        auto io = executor.makeQueue(Queue::Utility, UtilityWorker::IO);
        QVERIFY(cleanup.post([&] {
            cleanup_entered.set_value(std::this_thread::get_id());
            release_future.wait();
        }));
        QCOMPARE(cleanup_wait.wait_for(3s), std::future_status::ready);
        const auto cleanup_thread = cleanup_wait.get();

        QVERIFY(io.post([&] { io_ran.set_value(std::this_thread::get_id()); }));
        QCOMPARE(io_wait.wait_for(3s), std::future_status::ready);
        QVERIFY(io_wait.get() != cleanup_thread);

        auto shutdown = std::async(std::launch::async, [&] { executor.stopAndJoin(); });
        QCOMPARE(shutdown.wait_for(50ms), std::future_status::timeout);
        release_cleanup.set_value();
        shutdown.get();
        QVERIFY(!cleanup.post([] {}));
    }

    void lastIdleOriginalScopeWakesActualNativeShutdown_data()
    {
        QTest::addColumn<bool>("routed");
        QTest::newRow("utility-only") << false;
        QTest::newRow("core-and-utility") << true;
    }

    void lastIdleOriginalScopeWakesActualNativeShutdown()
    {
        QFETCH(bool, routed);
        using namespace execution;
        Executor executor{Executor::Config{}};
        const auto values = std::make_shared<OffGuiDeleter>(
            std::make_shared<SerialQueue>(executor.makeQueue(Queue::Utility)));
        const auto gui = QThread::currentThread();
        const auto retired_off_gui = std::make_shared<std::atomic_bool>(false);
        auto held = values->hold([retired_off_gui, gui] { *retired_off_gui = QThread::currentThread() != gui; });
        QVERIFY(held);
        if (routed) {
            auto core = executor.makeQueue(Queue::Core);
            auto ran = std::make_shared<QSemaphore>();
            QVERIFY(core.post([ran] { ran->release(); }));
            QVERIFY(ran->tryAcquire(1, TIMEOUT));
        }
        QObject receiver;
        const auto drained = std::make_shared<std::atomic_bool>(false);
        bool heartbeat{false};
        values->close([drained] { *drained = true; });
        QTimer::singleShot(0, &receiver, [&] { heartbeat = true; });
        QTRY_VERIFY_WITH_TIMEOUT(heartbeat, TIMEOUT);
        QVERIFY(!drained->load());
        QVERIFY(!retired_off_gui->load());
        held.reset();
        QTRY_VERIFY_WITH_TIMEOUT(drained->load(), TIMEOUT);
        executor.stopAndJoin();
        QVERIFY(retired_off_gui->load());
    }

    void routedControlAndCleanupProgressWhileCoreIsHeld()
    {
        using namespace execution;
        const auto executor = std::make_shared<Executor>(Executor::Config{});
        auto core = executor->makeQueue(Queue::Core);
        auto priority = executor->makeQueue(Queue::Priority);
        const auto utility = std::make_shared<SerialQueue>(executor->makeQueue(Queue::Utility));
        const auto gate = std::make_shared<Gate>();
        const auto release = qScopeGuard([gate] { gate->release.release(); });
        struct Probe {
            std::atomic<QThread*> core{nullptr}, priority{nullptr}, utility{nullptr};
            std::atomic_int written{0}, consumed{0};
            QSemaphore interrupted, disposed;
        };
        const auto probe = std::make_shared<Probe>();
        QVERIFY(core.post([gate, probe, utility] {
            probe->core = QThread::currentThread();
            gate->entered.release();
            gate->release.acquire();
            ++probe->written;
            utility->post([probe] { probe->consumed = 42; });
        }));
        QVERIFY(gate->entered.tryAcquire(1, TIMEOUT));
        core.close();
        QVERIFY(!core.post([] {}));
        QVERIFY(priority.post([probe] {
            probe->priority = QThread::currentThread();
            probe->interrupted.release();
        }));
        QVERIFY(utility->post([probe] {
            probe->utility = QThread::currentThread();
            probe->disposed.release();
        }));
        QVERIFY(probe->interrupted.tryAcquire(1, TIMEOUT));
        QVERIFY(probe->disposed.tryAcquire(1, TIMEOUT));
        QCOMPARE(probe->written.load(), 0);
        const auto gui = QThread::currentThread();
        for (auto* worker : {probe->core.load(), probe->priority.load(), probe->utility.load()}) {
            QVERIFY(worker && worker != gui);
        }
        QVERIFY(probe->core.load() != probe->priority.load());
        QVERIFY(probe->priority.load() != probe->utility.load());
        const auto drained = std::make_shared<std::atomic_bool>(false);
        bool heartbeat{false};
        QObject receiver;
        core.whenDrained([utility, drained] {
            utility->close();
            utility->whenDrained([drained] { *drained = true; });
        });
        QTimer::singleShot(0, &receiver, [&] { heartbeat = true; });
        QTRY_VERIFY(heartbeat);
        QVERIFY(!drained->load());
        QCOMPARE(probe->consumed.load(), 0);
        gate->release.release();
        QTRY_VERIFY(drained->load());
        executor->stopAndJoin();
        QCOMPARE(probe->written.load(), 1);
        QCOMPARE(probe->consumed.load(), 42);
    }

    void nativeCleanupAffinityRetiresOnNodeWhileControlRemainsIndependent()
    {
        using namespace execution;
        Executor executor{Executor::Config{}};
        const auto node = std::make_shared<SerialQueue>(executor.makeQueue(Queue::Node));
        auto priority = executor.makeQueue(Queue::Priority);
        const auto values = std::make_shared<OffGuiDeleter>(node);
        const auto gate = std::make_shared<Gate>();
        const auto release = qScopeGuard([gate] { gate->release.release(); });
        struct Probe {
            std::atomic<QThread*> node{nullptr}, cleanup{nullptr}, priority{nullptr};
            std::atomic_int disposed{0};
            QSemaphore read, interrupted;
        };
        const auto probe = std::make_shared<Probe>();
        QVERIFY(node->post([probe] {
            probe->node = QThread::currentThread();
            probe->read.release();
        }));
        QVERIFY(probe->read.tryAcquire(1, TIMEOUT));
        auto held = values->hold([probe, gate] {
            probe->cleanup = QThread::currentThread();
            gate->entered.release();
            gate->release.acquire();
            ++probe->disposed;
        });
        QVERIFY(held);
        held.reset();
        QVERIFY(gate->entered.tryAcquire(1, TIMEOUT));
        QVERIFY(probe->cleanup.load() == probe->node.load());
        QVERIFY(probe->node.load() != qApp->thread());
        QVERIFY(priority.post([probe] {
            probe->priority = QThread::currentThread();
            probe->interrupted.release();
        }));
        QVERIFY(probe->interrupted.tryAcquire(1, TIMEOUT));
        QVERIFY(probe->priority.load() != probe->node.load());
        QVERIFY(probe->priority.load() != qApp->thread());
        QObject receiver;
        const auto drained = std::make_shared<std::atomic_bool>(false);
        bool heartbeat{false};
        values->close([drained] { *drained = true; });
        QTimer::singleShot(0, &receiver, [&] { heartbeat = true; });
        QTRY_VERIFY(heartbeat);
        QVERIFY(!drained->load());
        QCOMPARE(probe->disposed.load(), 0);
        gate->release.release();
        QTRY_VERIFY(drained->load());
        executor.stopAndJoin();
        QCOMPARE(probe->disposed.load(), 1);
    }

    void domainCompletionDoesNotNeedGuiTurn()
    {
        using namespace execution;
        Executor executor{Executor::Config{}};
        auto outcomes = std::make_shared<OutcomeQueue>(
            std::make_shared<SerialQueue>(executor.makeQueue(Queue::Utility)));
        struct Probe {
            QSemaphore completed;
            std::atomic_bool worker_ok{false}, completion_ok{false};
        };
        const auto probe = std::make_shared<Probe>();
        bool started{false};
        std::thread submitter{[&] {
            started = bool(outcomes->postUtility(MakeTask([probe] {
                probe->worker_ok = QThread::currentThread() != qApp->thread();
                return 17;
            }, [probe](int value) {
                probe->completion_ok = value == 17 && QThread::currentThread() != qApp->thread();
                probe->completed.release();
            }, {})));
        }};
        submitter.join();
        QVERIFY(started);
        QVERIFY(probe->completed.tryAcquire(1, TIMEOUT));
        QVERIFY(probe->worker_ok);
        QVERIFY(probe->completion_ok);
        outcomes->close({});
        executor.stopAndJoin();
    }

    void acceptedDomainOutcomeSurvivesOwnerDestruction()
    {
        using namespace execution;
        Executor executor{Executor::Config{}};
        auto outcomes = std::make_shared<OutcomeQueue>(
            std::make_shared<SerialQueue>(executor.makeQueue(Queue::Utility)));
        auto gate = std::make_shared<Gate>();
        const auto release = qScopeGuard([gate] { gate->release.release(); });
        const auto consumed = std::make_shared<std::atomic_int>(0);
        QVERIFY(outcomes->postUtility(MakeTask([gate] {
            gate->entered.release();
            gate->release.acquire();
            return 3;
        }, [consumed](int value) { *consumed = value; }, {})));
        QVERIFY(gate->entered.tryAcquire(1, TIMEOUT));
        const auto drained = std::make_shared<std::atomic_bool>(false);
        outcomes->close([drained] { *drained = true; });
        QVERIFY(!outcomes->postUtility(MakeTask([] { return 7; }, [](int) { QFAIL("Work was accepted after close"); }, {})));
        outcomes.reset();
        QCOMPARE(consumed->load(), 0);
        gate->release.release();
        QTRY_VERIFY(drained->load());
        executor.stopAndJoin();
        QCOMPARE(consumed->load(), 3);
    }

    void taskOutcomesAreDeliveredOnGui()
    {
        using namespace execution;
        Executor executor{Executor::Config{}};
        auto core = executor.makeQueue(Queue::Core);
        auto outcomes = std::make_shared<OutcomeQueue>(
            std::make_shared<SerialQueue>(executor.makeQueue(Queue::Utility)));
        const auto gui_thread = QThread::currentThread();
        const auto worker_thread = std::make_shared<std::atomic<QThread*>>(nullptr);
        const auto post = guithread::QueuedPost();
        auto completed = std::make_shared<std::vector<int>>();
        const auto guard = std::make_unique<QObject>();
        const QPointer<QObject> view{guard.get()};
        const auto expect = [post, completed, view, gui_thread](int value) {
            post([view, completed, value, gui_thread] {
                if (!view) return;
                QCOMPARE(QThread::currentThread(), gui_thread);
                completed->push_back(value);
            });
        };
        QVERIFY(outcomes->post(core, MakeTask([worker_thread] {
            *worker_thread = QThread::currentThread();
            return 42;
        }, [expect](int value) { expect(value == 42 ? 1 : -1); }, {})));
        QVERIFY(outcomes->post(core, MakeTask([] {}, [expect] { expect(2); }, {})));
        QVERIFY(outcomes->post(core, MakeTask([value = std::make_unique<int>(7)]() mutable {
            return std::move(value);
        }, [expect](std::unique_ptr<int> value) { expect(value && *value == 7 ? 3 : -3); }, {})));
        QVERIFY(outcomes->post(core, MakeTask([]() -> int { throw std::runtime_error{"backend error"}; },
            [expect](int) { expect(-4); }, [expect](std::exception_ptr error) {
                try { std::rethrow_exception(error); }
                catch (const std::runtime_error& failure) { expect(std::string_view{failure.what()} == "backend error" ? 4 : -4); }
            })));
        QVERIFY(completed->empty());
        QTRY_COMPARE_WITH_TIMEOUT(completed->size(), size_t{4}, TIMEOUT);
        QCOMPARE(*completed, (std::vector<int>{1, 2, 3, 4}));
        QVERIFY(worker_thread->load() && worker_thread->load() != gui_thread);
        core.close();
        core.whenDrained([outcomes] { outcomes->close({}); });
        executor.stopAndJoin();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        QCOMPARE(completed->size(), size_t{4});
    }

    void queuedSnapshotQueryCancellationSkipsWork_data()
    {
        QTest::addColumn<bool>("shutdown");
        QTest::addColumn<bool>("stop_executor");
        QTest::newRow("running") << false << false;
        QTest::newRow("stopping") << true << false;
        QTest::newRow("executor-stopping") << false << true;
    }

    void queuedSnapshotQueryCancellationSkipsWork()
    {
        QFETCH(bool, shutdown);
        QFETCH(bool, stop_executor);
        using namespace execution;
        auto executor = std::make_shared<Executor>(Executor::Config{});
        const auto core = std::make_shared<SerialQueue>(executor->makeQueue(Queue::Core));
        auto gate = std::make_shared<Gate>();
        const auto unblock = qScopeGuard([gate] { gate->release.release(); });
        QVERIFY(core->post([gate] { gate->entered.release(); gate->release.acquire(); }));
        QVERIFY(gate->entered.tryAcquire(1, TIMEOUT));
        const auto ran = std::make_shared<std::atomic_bool>(false);
        const auto released_on_worker = std::make_shared<std::atomic_bool>(false);
        const auto notifications = std::make_shared<std::atomic_int>(0);
        const auto gui_thread = QThread::currentThread();
        auto backend = std::shared_ptr<int>{new int{1}, [released_on_worker, gui_thread](int* value) {
            *released_on_worker = QThread::currentThread() != gui_thread;
            delete value;
        }};
        const std::weak_ptr<int> backend_guard{backend};
        auto query = std::make_shared<SnapshotQuery<int>>([ran, backend = std::move(backend)] {
            *ran = true;
            return *backend;
        }, [notifications] { ++*notifications; }, [core](auto task) {
            const bool accepted = core->post([task] { task->execute(); task->deliver(); });
            return SubmitResult{accepted ? Rejection::None : Rejection::Transport};
        });
        query->request();
        query->close();
        query->close();
        query.reset();
        if (shutdown || stop_executor) core->close();
        std::future<void> stopped;
        if (stop_executor) {
            stopped = std::async(std::launch::async, [worker = executor] { worker->stopAndJoin(); });
            executor.reset();
        }
        QVERIFY(!ran->load());
        QCOMPARE(notifications->load(), 0);
        QVERIFY(!backend_guard.expired());
        if (stop_executor) QCOMPARE(stopped.wait_for(0ms), std::future_status::timeout);
        const auto drained = std::make_shared<std::atomic_bool>(false);
        core->close();
        core->whenDrained([drained] { *drained = true; });
        gate->release.release();
        QTRY_VERIFY_WITH_TIMEOUT(drained->load(), TIMEOUT);
        if (stop_executor) {
            stopped.get();
        } else if (executor) {
            executor->stopAndJoin();
        }
        QVERIFY(!ran->load());
        QCOMPARE(notifications->load(), 0);
        QVERIFY(backend_guard.expired());
        QVERIFY(released_on_worker->load());
    }

    void asyncCommandAfterWorkFinishesKeepsOutcome()
    {
        using namespace execution;
        Executor executor{Executor::Config{}};
        auto core = executor.makeQueue(Queue::Core);
        auto observer = std::make_unique<QObject>();
        const QPointer<QObject> view{observer.get()};
        const auto post = guithread::QueuedPost();
        const auto completions = std::make_shared<int>(0);
        const auto command = std::make_shared<AsyncCommand<int>>([view, post, completions] {
            post([view, completions] { if (view) ++*completions; });
        });
        QVERIFY(command->startWith([&core](auto done, auto failed) {
            auto task = MakeTask([] { return 42; }, std::move(done), std::move(failed));
            const bool accepted = core.post([task] { task->execute(); task->deliver(); });
            return SubmitResult{accepted ? Rejection::None : Rejection::Transport};
        }));
        auto gate = std::make_shared<Gate>();
        const auto unblock = qScopeGuard([gate] { gate->release.release(); });
        QVERIFY(core.post([gate] { gate->entered.release(); gate->release.acquire(); }));
        QVERIFY(gate->entered.tryAcquire(1, TIMEOUT));
        QCOMPARE(*completions, 0);
        observer.reset();
        QVERIFY(command->result());
        QCOMPARE(command->result()->value, std::optional<int>{42});
        gate->release.release();
        executor.stopAndJoin();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        QCOMPARE(*completions, 0);
        QCOMPARE(command->result()->value, std::optional<int>{42});
    }

    void taskCompletionSurvivesQueueHandleDestruction()
    {
        using namespace execution;
        Executor executor{Executor::Config{}};
        auto core = std::make_shared<SerialQueue>(executor.makeQueue(Queue::Core));
        auto outcomes = std::make_shared<OutcomeQueue>(
            std::make_shared<SerialQueue>(executor.makeQueue(Queue::Utility)));
        const auto gate = std::make_shared<Gate>();
        const auto unblock = qScopeGuard([gate] { gate->release.release(); });
        const auto post = guithread::QueuedPost();
        QObject receiver;
        const QPointer<QObject> view{&receiver};
        auto completions = std::make_shared<int>(0);
        QVERIFY(outcomes->post(*core, MakeTask([gate] {
            gate->entered.release();
            gate->release.acquire();
            return 42;
        }, [view, post, completions](int value) {
            post([view, completions, value] {
                if (!view) return;
                QCOMPARE(value, 42);
                ++*completions;
            });
        }, {})));
        QVERIFY(gate->entered.tryAcquire(1, TIMEOUT));
        const auto drained = std::make_shared<std::atomic_bool>(false);
        core->close();
        core->whenDrained([outcomes, drained] { outcomes->close([drained] { *drained = true; }); });
        core.reset();
        outcomes.reset();
        QVERIFY(!drained->load());
        gate->release.release();
        QTRY_VERIFY_WITH_TIMEOUT(drained->load(), TIMEOUT);
        executor.stopAndJoin();
        QTRY_COMPARE_WITH_TIMEOUT(*completions, 1, TIMEOUT);
    }

    void activeGuiCallbackRetainsOffGuiValueThroughReentrantShutdown()
    {
        using namespace execution;
        Executor executor{Executor::Config{}};
        auto core = std::make_shared<SerialQueue>(executor.makeQueue(Queue::Node));
        auto outcomes = std::make_shared<OutcomeQueue>(
            std::make_shared<SerialQueue>(executor.makeQueue(Queue::Utility)));
        auto utility = executor.makeQueue(Queue::Utility);
        const auto values = std::make_shared<OffGuiDeleter>(
            std::make_shared<SerialQueue>(executor.makeQueue(Queue::Utility)));
        const auto gui = QThread::currentThread();
        struct Value {
            QThread* gui;
            std::atomic_bool& destroyed_off_gui;
            ~Value() { destroyed_off_gui = QThread::currentThread() != gui; }
        };
        std::atomic_bool destroyed_off_gui{false};
        const auto post = guithread::QueuedPost();
        const auto stop = qScopeGuard([&] {
            if (core) core->close();
            if (outcomes) outcomes->close({});
            executor.stopAndJoin();
        });
        bool callback_done{false};
        const auto drained = std::make_shared<std::atomic_bool>(false);
        QVERIFY(outcomes->post(*core, MakeTask([values, gui, &destroyed_off_gui] {
            return DeleteOffGui<Value>([values](auto cleanup) { return values->hold(std::move(cleanup)); },
                [&] { return std::unique_ptr<Value>{new Value{gui, destroyed_off_gui}}; });
        }, [&, post](std::shared_ptr<Value> result) {
            post([&, result = std::move(result)] {
                QVERIFY(result);
                core->close();
                core->whenDrained([outcomes] { outcomes->close({}); });
                core.reset();
                outcomes.reset();
                values->close([drained] { *drained = true; });
                auto marker = std::make_shared<QSemaphore>();
                QVERIFY(utility.post([marker] { marker->release(); }));
                QVERIFY(marker->tryAcquire(1, TIMEOUT));
                QVERIFY(!destroyed_off_gui);
                QVERIFY(!drained->load());
                callback_done = true;
            });
        }, [](std::exception_ptr) { QFAIL("An accepted operation failed"); })));
        QTRY_VERIFY(callback_done);
        QTRY_VERIFY(drained->load());
        QVERIFY(destroyed_off_gui);
    }

    void offGuiDeleterDrainWaitsForGuiCallbackCompletion_data()
    {
        QTest::addColumn<bool>("use_core_probe");
        QTest::newRow("utility-probe") << false;
        QTest::newRow("core-probe") << true;
    }

    void offGuiDeleterDrainWaitsForGuiCallbackCompletion()
    {
        QFETCH(bool, use_core_probe);
        using namespace execution;
        Executor executor{Executor::Config{}};
        auto core = std::make_shared<SerialQueue>(executor.makeQueue(Queue::Node));
        auto outcomes = std::make_shared<OutcomeQueue>(
            std::make_shared<SerialQueue>(executor.makeQueue(Queue::Utility)));
        auto dispose = std::make_shared<SerialQueue>(executor.makeQueue(Queue::Utility));
        auto probe = use_core_probe ? executor.makeQueue(Queue::Core) : executor.makeQueue(Queue::Utility);
        const auto values = std::make_shared<OffGuiDeleter>(dispose);
        const auto gui = QThread::currentThread();
        struct State {
            std::atomic_bool result_off_gui{false}, completion_on_gui{false}, completion_released{false};
        };
        const auto observed = std::make_shared<State>();
        struct Result {
            std::shared_ptr<State> observed;
            QThread* gui;
            ~Result() { observed->result_off_gui = QThread::currentThread() != gui; }
        };
        const auto gate = std::make_shared<Gate>();
        const auto unblock = qScopeGuard([gate] { gate->release.release(); });
        auto cleanup_capture = std::shared_ptr<int>{new int, [observed, gui](int* value) {
            observed->completion_on_gui = QThread::currentThread() == gui;
            observed->completion_released = true;
            delete value;
        }};
        bool callback_active{false}, drained{false};
        const auto post = guithread::QueuedPost();
        int completions{0};
        QVERIFY(outcomes->post(*core, MakeTask([gate, values, observed, gui] {
            gate->entered.release();
            gate->release.acquire();
            return DeleteOffGui<Result>([values](auto cleanup) { return values->hold(std::move(cleanup)); },
                [observed, gui] { return std::unique_ptr<Result>{new Result{observed, gui}}; });
        }, [&, post, kept = std::move(cleanup_capture)](std::shared_ptr<Result> result) mutable {
            post([&, post, result = std::move(result), kept = std::move(kept)] {
                QVERIFY(result);
                QVERIFY(kept);
                ++completions;
                callback_active = true;
                core->close();
                core->whenDrained([outcomes] { outcomes->close({}); });
                core.reset();
                outcomes.reset();
                values->close([&, post, observed] {
                    post([&, observed] {
                        QVERIFY(!callback_active);
                        QVERIFY(observed->completion_released);
                        QVERIFY(observed->completion_on_gui);
                        QVERIFY(observed->result_off_gui);
                        drained = true;
                    });
                });
                const auto ran = std::make_shared<std::atomic_bool>(false);
                QVERIFY(probe.post([ran] { *ran = true; }));
                QTRY_VERIFY_WITH_TIMEOUT(ran->load(), TIMEOUT);
                QVERIFY(!observed->completion_released);
                QVERIFY(!observed->result_off_gui);
                QVERIFY(!drained);
                callback_active = false;
            });
        }, [](std::exception_ptr) { QFAIL("An accepted operation failed"); })));
        QVERIFY(gate->entered.tryAcquire(1, TIMEOUT));
        gate->release.release();
        QTRY_VERIFY_WITH_TIMEOUT(drained, TIMEOUT);
        executor.stopAndJoin();
        QCOMPARE(completions, 1);
    }
};

BITCOINQML_REGISTER_QT_TEST(ExecutorTests)
#include <test_executor.moc>
