// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/execution.h>
#include <qml/executor.h>
#include <qml/retainedvalue.h>
#include <test/mocks/manualscheduler.h>
#include <test/qt_test_registry.h>

#include <QScopeGuard>
#include <QtTest/QtTest>

#include <atomic>
#include <chrono>
#include <deque>
#include <future>
#include <latch>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

class ExecutorTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void closeDrainsInOrderAndNotifiesEarlyAndLateListeners()
    {
        using namespace execution;
        std::deque<std::function<void()>> pending;
        Executor executor{[&](Domain, uint64_t, std::function<void()> task) {
            pending.push_back(std::move(task));
            return true;
        }};
        auto queue = executor.makeWalletStrand();
        auto other = executor.makeWalletStrand();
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
        Executor executor{[&](Domain, uint64_t, std::function<void()> task) {
            pending.push_back(std::move(task));
            return true;
        }};
        auto first = executor.makeUtilityStrand();
        auto second = executor.makeUtilityStrand();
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
            Executor executor{[&](Domain, uint64_t, std::function<void()> task) {
                pending = std::move(task);
                return true;
            }};
            auto queue = executor.makeWalletStrand();
            QVERIFY(queue.post([&] { ran = true; }));
        }
        QVERIFY(!ran);
        pending();
        QVERIFY(ran);
    }

    void captureRetirementCanCloseAndPrecedesDrain()
    {
        using namespace execution;
        Executor executor{[](Domain, uint64_t, std::function<void()> task) {
            task();
            return true;
        }};
        auto queue = executor.makeWalletStrand();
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
        Executor executor{[&](Domain, uint64_t, std::function<void()> task) {
            if (std::exchange(reject, false)) {
                if (throws) throw std::runtime_error("Transport unavailable");
                return false;
            }
            task();
            return true;
        }};
        auto queue = executor.makeWalletStrand();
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
        auto wallet = executor.makeWalletStrand();
        auto node = executor.makeNodeStrand();
        auto idle = executor.makeWalletStrand();
        auto control = executor.makeControlStrand();
        auto rpc = executor.makeRpcStrand();
        auto signer = executor.makeSignerStrand();
        auto cleanup = executor.makeCleanupStrand();
        auto utility = executor.makeUtilityStrand();

        std::promise<void> release, wallet_started, signer_started, node_done, control_done, rpc_done, cleanup_done, utility_done, drained;
        bool released{false};
        const auto release_guard = qScopeGuard([&] {
            if (!std::exchange(released, true)) release.set_value();
        });
        const auto barrier = release.get_future().share();
        auto wallet_wait = wallet_started.get_future();
        auto signer_wait = signer_started.get_future();
        auto node_wait = node_done.get_future();
        auto control_wait = control_done.get_future();
        auto rpc_wait = rpc_done.get_future();
        auto cleanup_wait = cleanup_done.get_future();
        auto utility_wait = utility_done.get_future();
        auto drain_wait = drained.get_future();

        const bool wallet_posted = wallet.post([&] { wallet_started.set_value(); barrier.wait(); });
        const bool signer_posted = signer.post([&] { signer_started.set_value(); barrier.wait(); });
        const bool wallet_running = wallet_wait.wait_for(3s) == std::future_status::ready;
        const bool signer_running = signer_wait.wait_for(3s) == std::future_status::ready;
        const bool node_posted = node.post([&] { node_done.set_value(); });
        const bool control_posted = control.post([&] { control_done.set_value(); });
        const bool rpc_posted = rpc.post([&] { rpc_done.set_value(); });
        const bool cleanup_posted = cleanup.post([&] { cleanup_done.set_value(); });
        const bool utility_posted = utility.post([&] { utility_done.set_value(); });
        idle.whenDrained([&] { drained.set_value(); });
        idle.close();
        const bool node_finished = node_wait.wait_for(3s) == std::future_status::ready;
        const bool control_finished = control_wait.wait_for(3s) == std::future_status::ready;
        const bool rpc_finished = rpc_wait.wait_for(3s) == std::future_status::ready;
        const bool cleanup_finished = cleanup_wait.wait_for(3s) == std::future_status::ready;
        const bool utility_finished = utility_wait.wait_for(3s) == std::future_status::ready;
        const bool idle_finished = drain_wait.wait_for(3s) == std::future_status::ready;
        if (!std::exchange(released, true)) release.set_value();
        executor.stopAndJoin();

        QVERIFY(wallet_posted && signer_posted && node_posted && control_posted && rpc_posted && cleanup_posted && utility_posted);
        QVERIFY(wallet_running && signer_running);
        QVERIFY(node_finished);
        QVERIFY(control_finished);
        QVERIFY(rpc_finished);
        QVERIFY(cleanup_finished);
        QVERIFY(utility_finished);
        QVERIFY(idle_finished);
    }

    void additionalQueuesShareTheirDedicatedNodeAndControlWorkers()
    {
        using namespace execution;
        std::mutex mutex;
        std::vector<std::thread::id> node_ids;
        std::vector<std::thread::id> control_ids;
        Executor executor{Executor::Config{}};
        std::vector<SerialQueue> node_strands;
        std::vector<SerialQueue> control_strands;
        for (int i = 0; i < 12; ++i) {
            node_strands.push_back(executor.makeNodeStrand());
            QVERIFY(node_strands.back().post([&] {
                std::lock_guard lock{mutex};
                node_ids.push_back(std::this_thread::get_id());
            }));
            control_strands.push_back(executor.makeControlStrand());
            QVERIFY(control_strands.back().post([&] {
                std::lock_guard lock{mutex};
                control_ids.push_back(std::this_thread::get_id());
            }));
        }
        executor.stopAndJoin();
        QCOMPARE(node_ids.size(), node_strands.size());
        QCOMPARE(control_ids.size(), control_strands.size());
        for (const auto id : node_ids) QVERIFY(id == node_ids.front());
        for (const auto id : control_ids) QVERIFY(id == control_ids.front());
        QVERIFY(node_ids.front() != control_ids.front());
    }

    void concurrentCloseDrainsExactlyTheAcceptedPosts()
    {
        using namespace execution;
        Executor executor{Executor::Config{}};
        auto queue = executor.makeWalletStrand();
        std::atomic<unsigned> completed{0};
        std::promise<void> started;
        auto started_wait = started.get_future();
        unsigned accepted{0};
        std::thread producer{[&] {
            while (queue.post([&] { ++completed; })) {
                if (++accepted == 1) started.set_value();
                if (accepted % 16 == 0) std::this_thread::yield();
                if (accepted == 4000) break;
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
        std::deque<std::function<void()>> control_turns;
        std::shared_ptr<SerialQueue> outcomes;
        Executor executor{[&](Domain domain, uint64_t, std::function<void()> turn) {
            if (domain == Domain::Wallet) {
                outcomes->close();
                outcomes->whenDrained([&] { ++drains; });
                return false;
            }
            if (domain == Domain::Control) {
                control_turns.push_back(std::move(turn));
                return true;
            }
            return false;
        }};
        outcomes = std::make_shared<SerialQueue>(executor.makeControlStrand());
        auto cleanup = std::make_shared<ValueCleanupQueue>(outcomes);
        auto core = executor.makeWalletStrand();
        const auto result = cleanup->postWithOutcome(core, MakeTask([] {}, [&] { ++deliveries; }, {}));
        QCOMPARE(result.rejection, Rejection::Transport);
        QCOMPARE(drains, 0);
        QCOMPARE(control_turns.size(), size_t{1});
        auto notify = std::move(control_turns.front());
        control_turns.pop_front();
        notify();
        QCOMPARE(drains, 1);
        QCOMPARE(deliveries, 0);
        QVERIFY(control_turns.empty());
    }

    void shutdownRetiresAcceptedValuesOnTheirUtilityWorker()
    {
        using namespace execution;
        std::thread::id disposed;
        bool ran_on_queue_strand{false};
        Executor executor{Executor::Config{}};
        auto queue = std::make_shared<SerialQueue>(executor.makeUtilityStrand());
        auto cleanup = std::make_shared<ValueCleanupQueue>(queue);
        auto hold = cleanup->hold([queue, &ran_on_queue_strand, &disposed] {
            ran_on_queue_strand = queue->isCurrentThread();
            disposed = std::this_thread::get_id();
        });
        QVERIFY(hold);
        queue->close();
        QVERIFY(!cleanup->hold([] {}));
        auto wallet = executor.makeWalletStrand();
        QVERIFY(wallet.post([hold = std::move(hold)] {}));
        executor.stopAndJoin();
        QVERIFY(ran_on_queue_strand);
        QVERIFY(disposed != std::thread::id{});
        QVERIFY(disposed != std::this_thread::get_id());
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
        bool released{false};
        const auto release_guard = qScopeGuard([&] {
            if (!std::exchange(released, true)) release.set_value();
        });
        auto entered_wait = entered.get_future();
        Executor executor{Executor::Config{}};
        auto queue = executor.makeWalletStrand();
        QVERIFY(queue.post([&] {
            thread_local CleanupState cleanup_state{entered, release.get_future()}; // NOLINT(bitcoin-nontrivial-threadlocal): Tests thread exit.
        }));
        auto shutdown = std::async(std::launch::async, [&] { executor.stopAndJoin(); });
        const bool destructor_entered = entered_wait.wait_for(3s) == std::future_status::ready;
        const bool premature = shutdown.wait_for(0ms) == std::future_status::ready;
        if (!std::exchange(released, true)) release.set_value();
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
        bool released{false};
        const auto release_guard = qScopeGuard([&] {
            if (!std::exchange(released, true)) release_cleanup.set_value();
        });
        auto cleanup_wait = cleanup_entered.get_future();
        auto io_wait = io_ran.get_future();
        auto release_future = release_cleanup.get_future().share();

        Executor executor{Executor::Config{}};
        auto cleanup = executor.makeCleanupStrand();
        auto io = executor.makeUtilityStrand();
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
        const auto blocked_status = shutdown.wait_for(50ms);
        if (!std::exchange(released, true)) release_cleanup.set_value();
        shutdown.get();
        QCOMPARE(blocked_status, std::future_status::timeout);
        QVERIFY(!cleanup.post([] {}));
    }

    // Holding Wallet A's strand and Wallet A's cleanup strand must not block
    // node reads, Wallet B's strand, control work, or Wallet B's cleanup.
    void heldWalletStrandDoesNotBlockNodeOtherWalletControlOrCleanup()
    {
        using namespace execution;
        struct HoldState {
            std::latch wallet_a_entered{1}, wallet_a_release{1};
            std::latch cleanup_a_entered{1}, cleanup_a_release{1};
            std::atomic<bool> released{false};
            void releaseAll()
            {
                if (!released.exchange(true)) {
                    wallet_a_release.count_down();
                    cleanup_a_release.count_down();
                }
            }
        };

        auto holds = std::make_shared<HoldState>();
        Executor executor{Executor::Config{}};
        auto wallet_a = executor.makeWalletStrand();
        auto wallet_b = executor.makeWalletStrand();
        auto node = executor.makeNodeStrand();
        auto control = executor.makeControlStrand();
        auto cleanup_a = executor.makeCleanupStrand();
        auto cleanup_b = executor.makeCleanupStrand();
        const auto release_guard = qScopeGuard([holds] { holds->releaseAll(); });

        QVERIFY(wallet_a.post([holds] {
            holds->wallet_a_entered.count_down();
            holds->wallet_a_release.wait();
        }));
        QVERIFY(cleanup_a.post([holds] {
            holds->cleanup_a_entered.count_down();
            holds->cleanup_a_release.wait();
        }));
        holds->wallet_a_entered.wait();
        holds->cleanup_a_entered.wait();

        auto node_done = std::make_shared<std::promise<void>>();
        auto wallet_b_done = std::make_shared<std::promise<void>>();
        auto control_done = std::make_shared<std::promise<void>>();
        auto cleanup_b_done = std::make_shared<std::promise<void>>();
        auto node_wait = node_done->get_future();
        auto wallet_b_wait = wallet_b_done->get_future();
        auto control_wait = control_done->get_future();
        auto cleanup_b_wait = cleanup_b_done->get_future();

        const bool node_posted = node.post([node_done] { node_done->set_value(); });
        const bool wallet_b_posted = wallet_b.post([wallet_b_done] { wallet_b_done->set_value(); });
        const bool control_posted = control.post([control_done] { control_done->set_value(); });
        const bool cleanup_b_posted = cleanup_b.post([cleanup_b_done] { cleanup_b_done->set_value(); });

        const bool node_progressed = node_wait.wait_for(1s) == std::future_status::ready;
        const bool wallet_b_progressed = wallet_b_wait.wait_for(1s) == std::future_status::ready;
        const bool control_progressed = control_wait.wait_for(1s) == std::future_status::ready;
        const bool cleanup_b_progressed = cleanup_b_wait.wait_for(1s) == std::future_status::ready;

        holds->releaseAll();
        executor.stopAndJoin();

        QVERIFY(node_posted && wallet_b_posted && control_posted && cleanup_b_posted);
        QVERIFY2(control_progressed, "control strand stalled while Wallet A was held");
        QVERIFY2(node_progressed, "node strand stalled while Wallet A was held");
        QVERIFY2(wallet_b_progressed, "Wallet B strand stalled while Wallet A was held");
        QVERIFY2(cleanup_b_progressed, "Wallet B cleanup strand stalled while Wallet A cleanup was held");
    }

    void elasticPoolRetiresExcessIdleWorkersDownToWarmFloorAndRegrows()
    {
        using namespace execution;
        struct Burst {
            explicit Burst(std::ptrdiff_t count) : entered{count}, exited{count} {}
            std::latch entered;
            std::latch release{1};
            std::latch exited;
            std::atomic<bool> released{false};
            void open()
            {
                if (!released.exchange(true)) release.count_down();
            }
        };

        Executor executor{Executor::Config{.pool_warm_floor = 2, .pool_idle_timeout = 40ms}};
        std::vector<SerialQueue> strands;
        strands.reserve(5);
        for (int i = 0; i < 5; ++i) strands.push_back(executor.makeWalletStrand());

        {
            auto burst = std::make_shared<Burst>(5);
            const auto guard = qScopeGuard([burst] { burst->open(); });
            for (auto& strand : strands) {
                QVERIFY(strand.post([burst] {
                    burst->entered.count_down();
                    burst->release.wait();
                    burst->exited.count_down();
                }));
            }
            burst->entered.wait();
            QVERIFY(executor.poolWorkerCount() >= 5);
            burst->open();
            burst->exited.wait();
        }

        QVERIFY(QTest::qWaitFor([&] { return executor.poolWorkerCount() == 2; }, 3000));

        // Second burst after idle retirement exercises joinRetired() and pool re-growth.
        {
            auto burst = std::make_shared<Burst>(4);
            const auto guard = qScopeGuard([burst] { burst->open(); });
            for (size_t i = 0; i < 4; ++i) {
                QVERIFY(strands[i].post([burst] {
                    burst->entered.count_down();
                    burst->release.wait();
                    burst->exited.count_down();
                }));
            }
            burst->entered.wait();
            QVERIFY(executor.poolWorkerCount() >= 4);
            burst->open();
            burst->exited.wait();
        }

        QVERIFY(QTest::qWaitFor([&] { return executor.poolWorkerCount() == 2; }, 3000));
        executor.stopAndJoin();
        QCOMPARE(executor.poolWorkerCount(), size_t{0});
    }

    void serialQueueActionsOvertakeQueuedReads()
    {
        using namespace execution;
        std::deque<std::function<void()>> turns;
        Executor executor{[&](Domain, uint64_t, std::function<void()> turn) {
            turns.push_back(std::move(turn));
            return true;
        }};
        auto wallet = executor.makeWalletStrand();
        std::vector<std::string> order;
        QVERIFY(wallet.post(WorkClass::Read, [&] {
            order.emplace_back("read-1-running");
            // Queue multiple reads and interactive actions while read-1 executes;
            // actions overtake queued reads while preserving FIFO within each class.
            QVERIFY(wallet.post(WorkClass::Read, [&] { order.emplace_back("read-2"); }));
            QVERIFY(wallet.post(WorkClass::Read, [&] { order.emplace_back("read-3"); }));
            QVERIFY(wallet.post(WorkClass::Action, [&] { order.emplace_back("action-1"); }));
            QVERIFY(wallet.post(WorkClass::Action, [&] { order.emplace_back("action-2"); }));
        }));
        while (!turns.empty()) {
            auto next = std::move(turns.front());
            turns.pop_front();
            next();
        }
        const std::vector<std::string> expected{"read-1-running", "action-1", "action-2", "read-2", "read-3"};
        QCOMPARE(order, expected);
    }

    void serialQueueIsCurrentThreadTracksNestedInlineDispatch()
    {
        using namespace execution;
        Executor executor{[](Domain, uint64_t, std::function<void()> turn) {
            turn();
            return true;
        }};
        auto queue_a = executor.makeWalletStrand();
        auto queue_b = executor.makeControlStrand();
        QVERIFY(!queue_a.isCurrentThread());
        QVERIFY(!queue_b.isCurrentThread());
        bool inside_a_before{false}, inside_b_sees_a{true}, inside_b_sees_b{false}, inside_a_after{false};
        QVERIFY(queue_a.post([&] {
            inside_a_before = queue_a.isCurrentThread() && !queue_b.isCurrentThread();
            QVERIFY(queue_b.post([&] {
                inside_b_sees_a = queue_a.isCurrentThread();
                inside_b_sees_b = queue_b.isCurrentThread();
            }));
            inside_a_after = queue_a.isCurrentThread() && !queue_b.isCurrentThread();
        }));
        QVERIFY(inside_a_before);
        QVERIFY(!inside_b_sees_a);
        QVERIFY(inside_b_sees_b);
        QVERIFY(inside_a_after);
        QVERIFY(!queue_a.isCurrentThread());
        QVERIFY(!queue_b.isCurrentThread());
    }

    void invalidDomainProducesClosedQueue()
    {
        using namespace execution;
        ManualScheduler scheduler;
        auto invalid_manual = scheduler.executor().makeQueue(static_cast<Domain>(255));
        int effects{0};
        QVERIFY(!invalid_manual.post([&] { ++effects; }));
        QVERIFY(scheduler.turnsIdle());

        Executor real_executor{Executor::Config{}};
        auto invalid_real = real_executor.makeQueue(static_cast<Domain>(255));
        QVERIFY(!invalid_real.post([&] { ++effects; }));
        real_executor.stopAndJoin();
        QCOMPARE(effects, 0);
    }

    void manualSchedulerStepsDrainsAndRejectsByStrandHandle()
    {
        using namespace execution;
        ManualScheduler scheduler;
        auto wallet_a = scheduler.executor().makeWalletStrand();
        auto wallet_b = scheduler.executor().makeWalletStrand();
        auto node = scheduler.executor().makeNodeStrand();

        std::vector<std::string> ran;
        QVERIFY(wallet_a.post([&] { ran.emplace_back("a1"); }));
        QVERIFY(wallet_a.post([&] { ran.emplace_back("a2"); }));
        QVERIFY(wallet_b.post([&] { ran.emplace_back("b1"); }));
        QVERIFY(node.post([&] { ran.emplace_back("n1"); }));

        QVERIFY(scheduler.hasWork(wallet_a));
        QVERIFY(scheduler.hasWork(wallet_b));
        QVERIFY(scheduler.hasWork(node));

        // Step wallet_b only, leaving wallet_a and node queued.
        QVERIFY(scheduler.step(wallet_b));
        QCOMPARE(ran, (std::vector<std::string>{"b1"}));
        QVERIFY(!scheduler.hasWork(wallet_b));
        QVERIFY(scheduler.hasWork(wallet_a));

        // Drain wallet_a completely (2 tasks).
        scheduler.drain(wallet_a);
        QCOMPARE(ran, (std::vector<std::string>{"b1", "a1", "a2"}));
        QVERIFY(!scheduler.hasWork(wallet_a));
        QVERIFY(scheduler.hasWork(node));

        // Reject next dispatch on wallet_b specifically without rejecting node.
        scheduler.rejectNext(wallet_b);
        QVERIFY(!wallet_b.post([&] { ran.emplace_back("rejected"); }));
        QVERIFY(scheduler.step(Domain::Node));
        QCOMPARE(ran, (std::vector<std::string>{"b1", "a1", "a2", "n1"}));
        QVERIFY(scheduler.turnsIdle());
    }

    void whenDrainedDispatchesOnControlDomain()
    {
        using namespace execution;
        ManualScheduler scheduler;
        auto wallet = scheduler.executor().makeWalletStrand();
        int drained{0};
        wallet.whenDrained([&] { ++drained; });
        wallet.close();

        QCOMPARE(drained, 0);
        QVERIFY(!scheduler.hasWork(Domain::Utility));
        QVERIFY(scheduler.hasWork(Domain::Control));
        QVERIFY(scheduler.step(Domain::Control));
        QCOMPARE(drained, 1);
        QVERIFY(scheduler.turnsIdle());

        // Fallback inline when Control dispatch rejects.
        scheduler.rejectNext(Domain::Control);
        int inline_drained{0};
        wallet.whenDrained([&] { ++inline_drained; });
        QCOMPARE(inline_drained, 1);
        QVERIFY(scheduler.turnsIdle());
    }
};

BITCOINQML_REGISTER_QT_TEST(ExecutorTests)
#include <test_executor.moc>
