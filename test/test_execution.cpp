// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/execution.h>
#include <qml/offguideleter.h>
#include <qml/models/activitysnapshot.h>
#include <qml/walletlifecyclestate.h>
#include <test/mocks/manualexecutionenvironment.h>
#include <test/mocks/manualexecutor.h>
#include <test/qt_test_registry.h>

#include <QtTest/QtTest>
#include <QScopeGuard>
#include <QSemaphore>

#include <atomic>
#include <thread>

#include <deque>
#include <functional>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

namespace {
struct TestTask {
    virtual ~TestTask() = default;
    virtual void execute() = 0;
    virtual void notStarted(execution::NotStarted::Cause cause) = 0;
    virtual void deliver() = 0;
};

template <typename Work, typename Done>
std::shared_ptr<TestTask> MakeTask(Work work, Done done, std::function<void(std::exception_ptr)> failed)
{
    using Return = std::invoke_result_t<Work>;
    using Result = std::conditional_t<std::is_void_v<Return>, std::monostate, Return>;
    struct Packet final : TestTask {
        std::optional<Work> work;
        Done done;
        std::function<void(std::exception_ptr)> failed;
        std::optional<Result> result;
        std::exception_ptr error;
        Packet(Work w, Done d, std::function<void(std::exception_ptr)> f)
            : work(std::move(w)), done(std::move(d)), failed(std::move(f)) {}
        void execute() override
        {
            try {
                if constexpr (std::is_void_v<Return>) {
                    std::invoke(*work);
                    result.emplace();
                } else {
                    result.emplace(std::invoke(*work));
                }
            } catch (...) {
                error = std::current_exception();
            }
            work.reset();
        }
        void deliver() override
        {
            if (error) {
                if (failed) failed(error);
            } else if constexpr (std::is_void_v<Return>) {
                std::invoke(done);
            } else {
                std::invoke(done, std::move(*result));
            }
        }
        void notStarted(execution::NotStarted::Cause cause) override
        {
            error = std::make_exception_ptr(execution::NotStarted{cause});
            work.reset();
        }
    };
    return std::make_shared<Packet>(std::move(work), std::move(done), std::move(failed));
}
} // namespace

class ExecutionTests : public QObject
{
    Q_OBJECT
    static std::function<execution::SubmitResult(std::shared_ptr<TestTask>)> postTask(execution::WorkerQueue& queue, execution::WorkerQueue& outcomes)
    {
        return [&queue, &outcomes](std::shared_ptr<TestTask> task) {
            const bool accepted = queue.post([task, &outcomes] {
                task->execute();
                QVERIFY(outcomes.post([task] { task->deliver(); }));
            });
            return execution::SubmitResult{accepted ? execution::Rejection::None : execution::Rejection::Transport};
        };
    }
    static execution::SubmitResult postOutcome(execution::WorkerQueue& worker, const std::shared_ptr<execution::WorkerQueue>& outcomes,
                                               std::shared_ptr<TestTask> task)
    {
        if (!task) return {execution::Rejection::Invalid};
        if (outcomes->closed()) return {execution::Rejection::Closed};
        const bool accepted = worker.post([task = std::move(task), outcomes]() mutable {
            try { task->execute(); } catch (...) {}
            auto slot = std::make_shared<std::shared_ptr<TestTask>>(std::move(task));
            auto deliver = [slot] {
                if (auto current = std::exchange(*slot, {})) {
                    try { current->deliver(); } catch (...) {}
                }
            };
            if (!outcomes->post(deliver)) {
                outcomes->whenDrained(std::move(deliver));
            }
        });
        return {accepted ? execution::Rejection::None : execution::Rejection::Transport};
    }
    static std::shared_ptr<execution::OffGuiDeleter> cleanupQueue(execution::Executor& executor)
    {
        return std::make_shared<execution::OffGuiDeleter>(
            std::make_shared<execution::WorkerQueue>(executor.makeQueue(execution::WorkerKind::Priority)));
    }
    static std::shared_ptr<execution::WorkerQueue> outcomeQueue(execution::Executor& executor)
    {
        return std::make_shared<execution::WorkerQueue>(executor.makeQueue(execution::WorkerKind::Priority));
    }
    static void checkCleanupInterleaving(bool close_executor)
    {
        using namespace execution;
        ManualExecutor worker;
        auto queue = std::make_shared<WorkerQueue>(worker.executor().makeQueue(WorkerKind::Priority));
        auto values = std::make_shared<OffGuiDeleter>(queue);
        std::vector<std::shared_ptr<void>> held;
        int disposed{0};
        for (int index = 0; index < 257; ++index) {
            const auto owner = close_executor ? std::make_shared<OffGuiDeleter>(queue) : values;
            held.push_back(owner->hold([&] { ++disposed; }));
            QVERIFY(held.back());
        }
        QVERIFY(worker.quiescent());
        bool drained{false};
        if (close_executor) queue->whenDrained([&] { drained = true; });
        else values->close([&] { drained = true; });
        held.clear();
        QCOMPARE(disposed, 0);
        int retired_before_other{-1};
        QVERIFY(worker.outcomes.post([&] { retired_before_other = disposed; }));
        if (close_executor) worker.executor().stopAndJoin();
        QVERIFY(!drained);
        worker.drain();
        QCOMPARE(retired_before_other, 1);
        QCOMPARE(disposed, 257);
        QVERIFY(drained);
        QVERIFY(worker.quiescent());
    }

private Q_SLOTS:
    void cleanupReservedAfterWorkWaitsForItsOutcome()
    {
        using namespace execution;
        ManualExecutor env;
        auto delivery = outcomeQueue(env.executor());
        auto cleanup = std::make_shared<OffGuiDeleter>(
            std::make_shared<WorkerQueue>(env.executor().makeQueue(WorkerKind::Priority)));
        auto held = std::make_shared<std::shared_ptr<void>>();
        std::vector<int> order;
        const auto finish = qScopeGuard([&] { held.reset(); env.drain(); });
        QVERIFY(postOutcome(env.core, delivery, MakeTask([&] { order.push_back(1); },
            [&, held] { order.push_back(2); }, {})));
        *held = cleanup->hold([&] { order.push_back(3); });
        QVERIFY(*held);
        held.reset();
        cleanup->close([&] { order.push_back(4); });
        QVERIFY(!env.hasWork(WorkerKind::Priority));
        QVERIFY(env.step(WorkerKind::Pool));
        QCOMPARE(order, std::vector<int>({1}));
        QVERIFY(env.step(WorkerKind::Priority));
        QCOMPARE(order, std::vector<int>({1, 2}));
        QVERIFY(env.step(WorkerKind::Priority));
        QCOMPARE(order, std::vector<int>({1, 2, 3}));
        QVERIFY(env.step(WorkerKind::Priority));
        QCOMPARE(order, std::vector<int>({1, 2, 3, 4}));
        QVERIFY(env.quiescent());
    }
    void throwingInitialTransportRollsBackOnlyItsAdmission_data()
    {
        QTest::addColumn<bool>("priority");
        QTest::addColumn<bool>("retain");
        QTest::newRow("core") << false << false;
        QTest::newRow("core-retained") << false << true;
        QTest::newRow("priority") << true << false;
        QTest::newRow("priority-retained") << true << true;
    }
    void throwingInitialTransportRollsBackOnlyItsAdmission()
    {
        QFETCH(bool, priority);
        QFETCH(bool, retain);
        using namespace execution;
        bool reject{true};
        std::deque<std::function<void()>> turns;
        Executor executor{[&](WorkerKind, auto turn) {
            if (std::exchange(reject, false)) {
                if (retain) turns.push_back(std::move(turn));
                throw std::runtime_error{"transport refused"};
            }
            turns.push_back(std::move(turn));
            return true;
        }};
        auto work = executor.makeQueue(priority ? WorkerKind::Priority : WorkerKind::Pool);
        auto cleanup = std::make_shared<OffGuiDeleter>(std::make_shared<WorkerQueue>(executor.makeQueue(WorkerKind::Priority)));
        auto outcomes = executor.makeQueue(WorkerKind::Priority);
        const auto step = [&] { auto turn = std::move(turns.front()); turns.pop_front(); turn(); };
        int effects{0}, delivered{0}, disposed{0}, failed{0};
        const auto drain = qScopeGuard([&] { while (!turns.empty()) step(); });
        auto held = cleanup->hold([&] { ++disposed; });
        QVERIFY(held);
        const auto submit = [&] {
            return postTask(work, outcomes)(MakeTask([&] { ++effects; }, [&] { ++delivered; },
                [&](std::exception_ptr) { ++failed; }));
        };
        QVERIFY(!submit());
        QCOMPARE(turns.size(), retain ? size_t{1} : size_t{0});
        QVERIFY(submit());
        if (retain) step();
        QCOMPARE(effects, 0);
        QCOMPARE(delivered, 0);
        while (!turns.empty()) step();
        QCOMPARE(effects, 1);
        QCOMPARE(delivered, 1);
        QCOMPARE(failed, 0);
        QCOMPARE(disposed, 0);
        held.reset();
        step();
        QCOMPARE(disposed, 1);
        QVERIFY(turns.empty());
    }
    void throwingLaterCoreTransportKeepsEveryAcceptedOutcome_data()
    {
        QTest::addColumn<bool>("retain");
        QTest::newRow("before-handoff") << false;
        QTest::newRow("retained-callback") << true;
    }
    void throwingLaterCoreTransportKeepsEveryAcceptedOutcome()
    {
        QFETCH(bool, retain);
        using namespace execution;
        struct Turn { WorkerKind queue_kind; std::function<void()> run; };
        std::deque<Turn> turns;
        int core_posts{0}, destroyed{0};
        WorkerKind active{WorkerKind::Node}, destroyed_on{WorkerKind::Node};
        std::vector<int> effects, outcomes;
        Executor executor{[&](WorkerKind queue_kind, auto turn) {
            if (queue_kind == WorkerKind::Pool && ++core_posts == 2) {
                if (retain) turns.push_back({queue_kind, std::move(turn)});
                throw std::runtime_error{"later Core transport refused"};
            }
            turns.push_back({queue_kind, std::move(turn)});
            return true;
        }};
        auto core = executor.makeQueue(WorkerKind::Pool);
        auto delivery = outcomeQueue(executor);
        const auto drain = [&] {
            while (!turns.empty()) {
                auto turn = std::move(turns.front());
                turns.pop_front();
                active = turn.queue_kind;
                turn.run();
            }
        };
        const auto finish = qScopeGuard([&] { drain(); });
        auto capture = std::shared_ptr<void>{nullptr, [&](void*) {
            ++destroyed;
            destroyed_on = active;
        }};
        for (int value : {1, 2, 3}) {
            QVERIFY(postOutcome(core, delivery, MakeTask([&, value] {
                effects.push_back(value);
                return value;
            }, [&, value, owner = value == 2 ? capture : nullptr](int result) {
                QCOMPARE(active, WorkerKind::Priority);
                QCOMPARE(result, value);
                outcomes.push_back(result);
            }, {})));
        }
        capture.reset();
        executor.stopAndJoin();
        QVERIFY(effects.empty());
        drain();
        QCOMPARE(effects, std::vector<int>({1, 2, 3}));
        QCOMPARE(outcomes, effects);
        QCOMPARE(destroyed, 1);
        QCOMPARE(destroyed_on, WorkerKind::Priority);
        QVERIFY(turns.empty());
    }
    void finalAdmissionPreservesExistingDrain_data()
    {
        QTest::addColumn<bool>("accepted");
        QTest::newRow("last-accepted") << true;
        QTest::newRow("already-closed") << false;
    }
    void finalAdmissionPreservesExistingDrain()
    {
        QFETCH(bool, accepted);
        using namespace execution;
        ManualExecutor env;
        auto delivery = outcomeQueue(env.executor());
        auto cleanup = cleanupQueue(env.executor());
        int effects{0}, outcomes{0}, disposed{0};
        std::shared_ptr<void> held;
        const auto finish = qScopeGuard([&] { held.reset(); env.drain(); });
        const auto submit = [&] {
            return postOutcome(env.core, delivery, MakeTask([&] { ++effects; }, [&] { ++outcomes; }, {}));
        };
        if (accepted) {
            held = cleanup->hold([&] { ++disposed; });
            QVERIFY(held);
            QVERIFY(submit());
        }
        cleanup->close({});
        env.core.close();
        QVERIFY(!submit());
        QVERIFY(!cleanup->hold([&] { ++disposed; }));
        QCOMPARE(effects, 0);
        QCOMPARE(disposed, 0);
        env.drain();
        QCOMPARE(effects, int(accepted));
        QCOMPARE(outcomes, int(accepted));
        QCOMPARE(disposed, 0);
        held.reset();
        env.drain();
        QCOMPARE(disposed, int(accepted));
        QVERIFY(env.quiescent());
    }
    void newQueuesCannotReuseAClosedOwnersAdmission()
    {
        using namespace execution;
        ManualExecutor env;
        auto original = env.executor().makeQueue(WorkerKind::Pool);
        int first{0}, second{0};
        const auto finish = qScopeGuard([&] { env.drain(); });
        QVERIFY(original.post([&] { ++first; }));
        original.close();
        auto successor = env.executor().makeQueue(WorkerKind::Pool);
        QVERIFY(!original.post([&] { ++second; }));
        QVERIFY(successor.post([&] { ++second; }));
        env.executor().stopAndJoin();
        auto late = env.executor().makeQueue(WorkerKind::Pool);
        QVERIFY(!late.post([&] { ++second; }));
        QVERIFY(!successor.post([&] { ++first; }));
        QCOMPARE(first, 0);
        QCOMPARE(second, 0);
        env.drain();
        QCOMPARE(first, 1);
        QCOMPARE(second, 1);
        QVERIFY(env.quiescent());
    }
    void ownersRetainBothOriginalDrainCallbacks()
    {
        ManualExecutor env;
        auto first = cleanupQueue(env.executor());
        auto second = cleanupQueue(env.executor());
        std::vector<int> drained;
        auto one = first->hold([] {});
        auto two = second->hold([] {});
        QVERIFY(one && two);
        const auto finish = qScopeGuard([&] { one.reset(); two.reset(); env.drain(); });
        first->close([&] { drained.push_back(1); });
        second->close([&] { drained.push_back(2); });
        QVERIFY(env.quiescent());
        one.reset();
        env.drain();
        QCOMPARE(drained, std::vector<int>({1}));
        two.reset();
        env.drain();
        QCOMPARE(drained, std::vector<int>({1, 2}));
        QVERIFY(env.quiescent());
    }
    void releasingABorrowKeepsTheOriginalOwnerAlive()
    {
        using namespace execution;
        ManualExecutor env;
        auto values = cleanupQueue(env.executor());
        int disposed{0};
        auto original = values->hold([&] { ++disposed; });
        QVERIFY(original);
        auto borrowed = original;
        borrowed.reset();
        QVERIFY(!env.step(WorkerKind::Priority));
        values->close({});
        QVERIFY(!env.step(WorkerKind::Priority));
        QCOMPARE(disposed, 0);
        original.reset();
        QVERIFY(env.step(WorkerKind::Priority));
        QCOMPARE(disposed, 1);
        QVERIFY(env.quiescent());
    }
    void retiredOwnerWaitsForTheLastBorrowAndItsCleanup()
    {
        using namespace execution;
        ManualExecutor env;
        auto values = cleanupQueue(env.executor());
        int disposed{0}, drained{0};
        auto held = values->hold([&] { ++disposed; });
        QVERIFY(held);
        const auto finish = qScopeGuard([&] { held.reset(); env.drain(); });
        values->close([&] { ++drained; });
        values.reset();
        QVERIFY(!env.step(WorkerKind::Priority));
        held.reset();
        QVERIFY(env.step(WorkerKind::Priority));
        QCOMPARE(disposed, 1);
        QCOMPARE(drained, 0);
        QVERIFY(env.step(WorkerKind::Priority));
        QCOMPARE(drained, 1);
        QVERIFY(env.quiescent());
    }
    void cancelledTransportCannotReenterQueuedCleanup_data()
    {
        QTest::addColumn<bool>("control");
        QTest::newRow("Core-transport") << false;
        QTest::newRow("Control-transport") << true;
    }
    void cancelledTransportCannotReenterQueuedCleanup()
    {
        QFETCH(bool, control);
        using namespace execution;
        ManualExecutor env;
        const auto queue_kind = control ? WorkerKind::Priority : WorkerKind::Pool;
        auto work = env.executor().makeQueue(queue_kind);
        auto values = cleanupQueue(env.executor());
        auto delivery = outcomeQueue(env.executor());
        int effects{0}, completed{0}, cancelled{0}, disposed{0}, drained{0};
        std::atomic<uint64_t> source{0};
        const auto finish = qScopeGuard([&] { env.drain(); });
        auto held = values->hold([&] { ++disposed; });
        QVERIFY(held);
        QVERIFY(postOutcome(work, delivery, MakeTask([&, revision = source.load()] {
            if (source.load() != revision) throw NotStarted{NotStarted::Cause::Cancelled};
            ++effects;
        }, [&] { ++completed; }, [&, held = std::move(held)](auto error) {
            QCOMPARE(NotStartedCause(error), std::make_optional(NotStarted::Cause::Cancelled));
            ++cancelled;
        })));
        values->close([&] { ++drained; });
        source.fetch_add(1);
        auto stale = env.take(queue_kind);
        QVERIFY(stale);
        stale();
        QCOMPARE(cancelled, 0);
        QVERIFY(env.step(WorkerKind::Priority));
        QCOMPARE(cancelled, 1);
        stale();
        QCOMPARE(effects, 0);
        QCOMPARE(completed, 0);
        QCOMPARE(disposed, 0);
        QVERIFY(env.step(WorkerKind::Priority));
        QCOMPARE(disposed, 1);
        QCOMPARE(drained, 0);
        env.drain();
        QCOMPARE(drained, 1);
        QCOMPARE(cancelled, 1);
        QVERIFY(env.turnsIdle());
    }
    void unavailableRetainedValuePortsNeverConstructValues()
    {
        int constructed{0};
        const auto factory = [&] { ++constructed; return std::make_unique<int>(42); };
        QVERIFY(!execution::DeleteOffGui<int>(execution::OffGuiDelete{}, factory));
        QCOMPARE(constructed, 0);

        ManualExecutor env;
        auto queue = std::make_shared<execution::WorkerQueue>(env.executor().makeQueue(execution::WorkerKind::Priority));
        auto values = std::make_shared<execution::OffGuiDeleter>(queue);
        bool drained{false};
        int disposed{0};
        values->close([&] { drained = true; });
        QVERIFY(!values->hold([&] { ++disposed; }));
        QVERIFY(!execution::DeleteOffGui<int>(values->reserve(), factory));
        env.drain();
        QCOMPARE(constructed, 0);
        QCOMPARE(disposed, 0);
        QVERIFY(drained);
        QVERIFY(env.quiescent());
    }
    void rejectedProvisionalHoldRetiresItsReservation()
    {
        using namespace execution;
        ManualExecutor env;
        auto queue = std::make_shared<WorkerQueue>(env.executor().makeQueue(WorkerKind::Priority));
        auto values = std::make_shared<OffGuiDeleter>(queue);
        int constructed{0}, disposed{0};
        const OffGuiDelete reject = [&](auto cleanup) -> std::shared_ptr<void> {
            auto provisional = values->hold([&, cleanup = std::move(cleanup)] {
                cleanup();
                ++disposed;
            });
            if (!provisional) throw std::logic_error{"Expected a provisional hold"};
            return {};
        };
        QVERIFY(!DeleteOffGui<int>(reject, [&] { ++constructed; return std::make_unique<int>(42); }));
        QCOMPARE(constructed, 0);
        QCOMPARE(disposed, 0);
        QVERIFY(env.step(WorkerKind::Priority));
        QCOMPARE(disposed, 1);
        QVERIFY(env.quiescent());
    }
    void staleTransportCannotResolveANewerTask()
    {
        using namespace execution;
        ManualExecutor env;
        const auto submit = postTask(env.core, env.outcomes);
        int original_effects{0}, original_outcomes{0}, next_effects{0}, next_outcomes{0};
        const auto cleanup = qScopeGuard([&] { env.drain(); });
        QVERIFY(submit(MakeTask([&] { ++original_effects; }, [&] { ++original_outcomes; }, {})));
        auto original = env.take(WorkerKind::Pool);
        QVERIFY(original);
        original();
        env.drain();
        QCOMPARE(original_effects, 1);
        QCOMPARE(original_outcomes, 1);
        QVERIFY(submit(MakeTask([&] { ++next_effects; }, [&] { ++next_outcomes; }, {})));
        original();
        QCOMPARE(original_effects, 1);
        QCOMPARE(original_outcomes, 1);
        QCOMPARE(next_effects, 0);
        QVERIFY(env.hasWork(WorkerKind::Pool));
        env.drain();
        env.core.close();
        original();
        QCOMPARE(original_effects, 1);
        QCOMPARE(original_outcomes, 1);
        QCOMPARE(next_effects, 1);
        QCOMPARE(next_outcomes, 1);
        QVERIFY(env.quiescent());
    }
    void feeReceiptKeepsConcurrentNativeFactsIndependent()
    {
        ManualExecutor env;
        auto core = env.executor().makeQueue(execution::WorkerKind::Pool);
        auto utility = env.executor().makeQueue(execution::WorkerKind::Priority);
        int reads{0}, fee_observed{0}, facts_observed{0}, outcome_value{0};
        QSemaphore start, posted;
        std::thread native{[&] {
            start.acquire();
            env.post()([&] { ++facts_observed; });
            posted.release();
        }};
        const auto cleanup = qScopeGuard([&] {
            start.release();
            if (native.joinable()) native.join();
            env.drain();
            env.publishAll();
        });
        QVERIFY(postTask(core, utility)(MakeTask([&] { ++reads; return 42; }, [&](int value) {
            outcome_value = value;
            start.release();
            posted.acquire();
            env.post()([&] { ++fee_observed; });
        }, {})));
        QVERIFY(env.step(execution::WorkerKind::Pool));
        QCOMPARE(reads, 1);
        QCOMPARE(fee_observed, 0);
        QCOMPARE(facts_observed, 0);
        QVERIFY(env.step(execution::WorkerKind::Priority));
        native.join();
        QCOMPARE(outcome_value, 42);
        auto fee = env.takePublicationBack();
        QVERIFY(fee);
        QVERIFY(!env.publicationsIdle());
        env.publishAll();
        QCOMPARE(facts_observed, 1);
        QCOMPARE(fee_observed, 0);
        fee();
        QCOMPARE(facts_observed, 1);
        QCOMPARE(fee_observed, 1);
        QVERIFY(env.turnsIdle());
        QVERIFY(env.publicationsIdle());
    }
    void manualDuplicatePublicationCopiesMutableCapture()
    {
        ManualExecutionEnvironment env;
        std::vector<int> observed;
        const auto cleanup = qScopeGuard([&] { env.stop(); env.publishAll(); });
        env.post([state = 0, &observed]() mutable { observed.push_back(++state); });
        QVERIFY(env.duplicateFirstPublication());
        QCOMPARE(env.loadCount(), size_t{2});
        QVERIFY(observed.empty());
        env.publishAll();
        QCOMPARE(observed, std::vector<int>({1, 1}));
        QVERIFY(env.quiescent());
    }
    void routedNativeCleanupIngressKeepsOriginalManualOutcome()
    {
        using namespace execution;
        ManualExecutor env;
        auto values = cleanupQueue(env.executor());
        int disposed{0}, outcomes{0};
        auto held = values->hold([&] { ++disposed; });
        QVERIFY(held);
        values->close([&] { ++outcomes; });
        QVERIFY(env.quiescent());
        QSemaphore start;
        std::atomic_bool finished{false};
        std::thread native{[&, held = std::move(held)]() mutable {
            start.acquire();
            held.reset();
            finished = true;
        }};
        const auto cleanup = qScopeGuard([&] {
            start.release();
            if (native.joinable()) native.join();
            env.drain();
        });
        start.release();
        QVERIFY(QTest::qWaitFor([&] {
            (void)env.queuedCount();
            (void)env.quiescent();
            return finished.load();
        }, 3000));
        native.join();
        QCOMPARE(env.queuedCount(), size_t{1});
        auto cleanup_queue = env.take(WorkerKind::Priority);
        QVERIFY(cleanup_queue);
        QCOMPARE(disposed, 0);
        QCOMPARE(outcomes, 0);
        cleanup_queue();
        QCOMPARE(disposed, 1);
        QCOMPARE(outcomes, 0);
        auto outcome = env.take(WorkerKind::Priority);
        QVERIFY(outcome);
        outcome();
        QCOMPARE(outcomes, 1);
        QVERIFY(env.quiescent());
    }
    void manualTransportSmallCallableDestructionMayReenter()
    {
        ManualExecutionEnvironment env;
        struct Probe {
            ManualExecutionEnvironment* environment;
            bool armed{false}, queued_phase{false}, busy_during_queued_destruction{false};
            int copies{0}, destroyed{0}, callbacks{0}, observed{0};
            void reenter() {
                (void)environment->publicationsIdle();
                if (queued_phase && !environment->transportIdle()) busy_during_queued_destruction = true;
                environment->post([this] { ++observed; });
            }
        } probe{&env};
        const auto cleanup = qScopeGuard([&] {
            probe.armed = false;
            env.stop(); env.publishAll();
        });
        struct SmallCallable {
            Probe* probe;
            explicit SmallCallable(Probe* value) : probe(value) {}
            SmallCallable(const SmallCallable& other) noexcept : probe(other.probe) {
                if (probe->armed) { ++probe->copies; probe->reenter(); }
            }
            void operator()() const { ++probe->callbacks; }
            ~SmallCallable() { if (probe->armed) { ++probe->destroyed; probe->reenter(); } }
        };
        env.restart(SmallCallable{&probe});
        probe.armed = true; // Client copy/destructor hooks arm after registration.
        env.restart([] {}); // Replacement retires the boxed callable outside lock.
        QVERIFY(probe.destroyed > 0);
        env.stop();
        probe.armed = false;
        env.restart(SmallCallable{&probe});
        probe.armed = true;
        const auto before_stop = probe.destroyed;
        env.stop();
        QVERIFY(probe.destroyed > before_stop);
        env.publishAll();
        QCOMPARE(probe.callbacks, 0);
        QVERIFY(env.quiescent());
        probe.armed = false;
        env.post(SmallCallable{&probe});
        probe.armed = true;
        probe.queued_phase = true;
        QVERIFY(env.publishNext()); // Extract/invoke/destroy queued small callable.
        QCOMPARE(probe.callbacks, 1);
        QVERIFY(probe.busy_during_queued_destruction);
        probe.queued_phase = false;
        env.publishAll();
        QVERIFY(probe.observed > 0);
        QVERIFY(env.quiescent());
        env.restart({});
        QVERIFY(env.transportIdle());
        env.advance(std::chrono::milliseconds{250});
        QCOMPARE(probe.callbacks, 1);
        QVERIFY(env.quiescent());
    }
    void manualTransportNativeIngressKeepsDeliveryControlled()
    {
        ManualExecutor env;
        auto core = env.executor().makeQueue(execution::WorkerKind::Pool);
        auto utility = env.executor().makeQueue(execution::WorkerKind::Priority);
        const auto submit = postTask(core, utility);
        std::atomic<int> effects{0}, outcomes{0}, publications{0};
        std::atomic_bool finished{false}, rejected{false};
        QSemaphore start;
        std::thread native{[&] {
            start.acquire();
            for (int index = 0; index < 8; ++index) {
                const auto started = submit(MakeTask([&] { ++effects; }, [&] { ++outcomes; }, {}));
                if (!started) rejected = true;
                env.post()([&] { ++publications; });
            }
            finished = true;
        }};
        const auto cleanup = qScopeGuard([&] {
            start.release();
            if (native.joinable()) native.join();
            env.drain(); env.publishAll();
        });
        start.release();
        QVERIFY(QTest::qWaitFor([&] {
            (void)env.turnsIdle();
            (void)env.publicationsIdle();
            return finished.load();
        }, 3000));
        native.join();
        QVERIFY(!rejected);
        QCOMPARE(effects.load(), 0);
        QCOMPARE(outcomes.load(), 0);
        QCOMPARE(publications.load(), 0);
        QVERIFY(!env.publicationsIdle());
        QVERIFY(!env.turnsIdle());
        env.drain();
        QCOMPARE(effects.load(), 8);
        QCOMPARE(outcomes.load(), 8);
        QCOMPARE(publications.load(), 0);
        QVERIFY(env.turnsIdle());
        env.publishAll();
        QCOMPARE(publications.load(), 8);
        QVERIFY(env.turnsIdle());
        QVERIFY(env.publicationsIdle());
    }
    void manualTransportRetiredTimerCaptureMayReenter()
    {
        ManualExecutionEnvironment env;
        int destroyed{0}, published{0};
        const auto cleanup = qScopeGuard([&] { env.stop(); env.publishAll(); });
        auto capture = std::shared_ptr<int>{new int{0}, [&](int* value) {
            delete value;
            ++destroyed;
            (void)env.trace();
            env.post([&] { ++published; });
        }};
        env.restart([capture] {});
        capture.reset();
        env.stop(); // Last capture destructor must run outside transport mutex.
        QCOMPARE(destroyed, 1);
        QCOMPARE(published, 0);
        QCOMPARE(env.loadCount(), size_t{1});
        env.publishAll();
        QCOMPARE(published, 1);
        QVERIFY(env.quiescent());
        int expired{0};
        env.restart([&] { ++expired; env.post([&] { ++published; }); });
        env.advance(std::chrono::milliseconds{249});
        QCOMPARE(expired, 0);
        env.advance(std::chrono::milliseconds{1});
        QCOMPARE(expired, 1);
        QCOMPARE(published, 1);
        env.publishAll();
        QCOMPARE(published, 2);
        QVERIFY(env.quiescent());
    }
    void originalBorrowKeepsCleanupAliveAfterItsOwnerCloses()
    {
        using namespace execution;
        ManualExecutor env;
        auto values = cleanupQueue(env.executor());
        int disposed{0};
        auto held = values->hold([&] { ++disposed; });
        QVERIFY(held);
        auto borrowed = held;
        values->close({});
        held.reset();
        values.reset();
        QVERIFY(!env.step(WorkerKind::Priority));
        borrowed.reset();
        QVERIFY(env.step(WorkerKind::Priority));
        QCOMPARE(disposed, 1);
        env.drain();
        QVERIFY(env.quiescent());
    }
    void closingOneOwnerCannotRetireItsSiblingsResource()
    {
        using namespace execution;
        ManualExecutor env;
        auto first = cleanupQueue(env.executor());
        auto second = cleanupQueue(env.executor());
        int first_retired{0}, second_retired{0};
        auto a = first->hold([&] { ++first_retired; });
        auto b = second->hold([&] { ++second_retired; });
        QVERIFY(a && b);
        first->close({});
        QVERIFY(!first->hold([] {}));
        auto later = second->hold([&] { ++second_retired; });
        QVERIFY(later);
        a.reset();
        env.drain();
        QCOMPARE(first_retired, 1);
        QCOMPARE(second_retired, 0);
        second->close({});
        b.reset();
        later.reset();
        env.drain();
        QCOMPARE(first_retired, 1);
        QCOMPARE(second_retired, 2);
        QVERIFY(env.quiescent());
    }

    void releasingScopeRetiresUnrequestedCleanupInBoundedBatches()
    {
        checkCleanupInterleaving(false);
    }

    void retiredOwnerRejectsLaterWorkForItsResource()
    {
        using namespace execution;
        ManualExecutor env;
        auto values = cleanupQueue(env.executor());
        int disposed{0}, touched_after_retirement{0};
        auto held = values->hold([&] { ++disposed; });
        QVERIFY(held);
        values->close({});
        held.reset();
        QVERIFY(env.hasWork(WorkerKind::Priority));
        QVERIFY(!values->hold([&] { ++touched_after_retirement; }));
        env.drain();
        QCOMPARE(disposed, 1);
        QCOMPARE(touched_after_retirement, 0);
        QVERIFY(env.quiescent());
    }

    void closingLargeIdleInventoryDispatchesBoundedTurns()
    {
        checkCleanupInterleaving(true);
    }

    void missingDispatcherAdmitsNoWork()
    {
        using namespace execution;
        Executor executor{Executor::Dispatch{}};
        auto core = executor.makeQueue(WorkerKind::Pool);
        int effects{0};
        QVERIFY(!core.post([&] { ++effects; }));
        core.close();
        QCOMPARE(effects, 0);
    }
    void cancellingWaitingCoreAndPriorityWorkOwnsEveryOutcome()
    {
        using namespace execution;
        ManualExecutor env;
        auto core = env.executor().makeQueue(WorkerKind::Pool);
        auto other = env.executor().makeQueue(WorkerKind::Pool);
        auto priority = env.executor().makeQueue(WorkerKind::Priority);
        auto outcomes = env.executor().makeQueue(WorkerKind::Priority);
        std::atomic<uint64_t> original{0}, revoked{0};
        int effects{0}, completed{0}, cancelled{0};
        const auto finish = qScopeGuard([&] { env.drain(); });
        const auto submit = [&](WorkerQueue& queue, const std::atomic<uint64_t>& source) {
            return postTask(queue, outcomes)(MakeTask([&, revision = source.load()] {
                if (source.load() != revision) throw NotStarted{NotStarted::Cause::Cancelled};
                ++effects;
            }, [&] { ++completed; }, [&](auto error) {
                QCOMPARE(NotStartedCause(error), std::make_optional(NotStarted::Cause::Cancelled));
                ++cancelled;
            }));
        };
        QVERIFY(submit(core, original));
        QVERIFY(submit(core, revoked));
        QVERIFY(submit(other, revoked));
        QVERIFY(submit(priority, revoked));
        revoked.fetch_add(1);
        env.drain();
        QCOMPARE(effects, 1);
        QCOMPARE(completed, 1);
        QCOMPARE(cancelled, 3);
        QVERIFY(submit(other, revoked));
        env.drain();
        QCOMPARE(effects, 2);
        QCOMPARE(completed, 2);
        QCOMPARE(cancelled, 3);
        QVERIFY(env.turnsIdle());
    }
    void cancelledPacketRetiresItsCaptureAndKeepsItsFailure()
    {
        using namespace execution;
        ManualExecutor env;
        auto values = cleanupQueue(env.executor());
        int effects{0}, failures{0}, disposed{0};
        auto held = values->hold([&] { ++disposed; });
        QVERIFY(held);
        const auto finish = qScopeGuard([&] { env.drain(); });
        auto task = MakeTask([&, held = std::move(held)] { ++effects; }, [] {}, [&](auto error) {
            try { std::rethrow_exception(error); }
            catch (const NotStarted& stopped) {
                QCOMPARE(stopped.cause, NotStarted::Cause::Cancelled);
                QCOMPARE(QString::fromLatin1(stopped.what()), QStringLiteral("Task did not start"));
                ++failures;
            }
        });
        task->notStarted(NotStarted::Cause::Cancelled);
        QVERIFY(env.outcomes.post([task = std::move(task)] { task->deliver(); }));
        env.drain();
        QCOMPARE(effects, 0);
        QCOMPARE(failures, 1);
        QCOMPARE(disposed, 1);
        QVERIFY(env.quiescent());
    }
    void cancellingOneWaitingReadPreservesItsSuccessor()
    {
        using namespace execution;
        ManualExecutor env;
        const auto post = postTask(env.core, env.outcomes);
        std::vector<int> effects, outcomes;
        const auto finish = qScopeGuard([&] { env.drain(); });
        std::atomic<uint64_t> source{0};
        const auto submit = [&](int value, bool check_revision) {
            return post(MakeTask([&, value, check_revision, revision = source.load()] {
                if (check_revision && source.load() != revision) throw NotStarted{NotStarted::Cause::Cancelled};
                effects.push_back(value);
                return value;
            }, [&](int result) { outcomes.push_back(result); }, [&, value](auto error) {
                QCOMPARE(NotStartedCause(error), std::make_optional(NotStarted::Cause::Cancelled));
                outcomes.push_back(-value);
            }));
        };
        QVERIFY(submit(1, false));
        QVERIFY(submit(2, true));
        source.fetch_add(1);
        QVERIFY(submit(3, true));
        env.drain();
        QCOMPARE(effects, std::vector<int>({1, 3}));
        QCOMPARE(outcomes, std::vector<int>({1, -2, 3}));
        QVERIFY(env.quiescent());
    }
    void reservedCleanupWaitsForTheOutcomeAndTheBorrow()
    {
        using namespace execution;
        ManualExecutor env;
        auto values = cleanupQueue(env.executor());
        auto delivery = outcomeQueue(env.executor());
        int effects{0}, outcomes{0}, disposed{0}, drained{0};
        auto original = values->hold([&] { ++disposed; });
        QVERIFY(original);
        auto borrowed = original;
        const auto finish = qScopeGuard([&] { borrowed.reset(); original.reset(); env.drain(); });
        QVERIFY(postOutcome(env.core, delivery, MakeTask([&] { ++effects; },
            [&, original = std::move(original)] { ++outcomes; }, {})));
        values->close([&] { ++drained; });
        env.core.close();
        QVERIFY(!values->hold([] {}));
        QVERIFY(!env.core.post([] {}));
        QVERIFY(!env.hasWork(WorkerKind::Priority));
        QVERIFY(env.step(WorkerKind::Pool));
        QCOMPARE(effects, 1);
        QCOMPARE(outcomes, 0);
        borrowed.reset();
        QCOMPARE(disposed, 0);
        QVERIFY(env.step(WorkerKind::Priority));
        QCOMPARE(outcomes, 1);
        QCOMPARE(disposed, 0);
        QVERIFY(env.step(WorkerKind::Priority));
        QCOMPARE(disposed, 1);
        QCOMPARE(drained, 0);
        QVERIFY(env.step(WorkerKind::Priority));
        QCOMPARE(drained, 1);
        QVERIFY(env.quiescent());
    }
    void parentClosureActivatesCleanupWithoutAnotherAdmission()
    {
        using namespace execution;
        ManualExecutor env;
        auto values = cleanupQueue(env.executor());
        int disposed{0};
        auto borrowed = values->hold([&] { ++disposed; });
        QVERIFY(borrowed);
        values->close({});
        QVERIFY(!values->hold([] {}));
        QVERIFY(!env.step(WorkerKind::Priority));
        borrowed.reset();
        env.drain();
        QCOMPARE(disposed, 1);
        QVERIFY(env.quiescent());
    }
    void subscriptionDecisionsDoNotResurrectAfterRetirement()
    {
        using namespace walletlifecycle;
        State state;
        QCOMPARE(state.phase(), Phase::Registering);
        QVERIFY(!state.apply(Event::Notification));
        QVERIFY(!state.apply(Event::CleanupFinished));
        QCOMPARE(state.apply(Event::Registered), std::make_optional(UpdateKind::Ready));
        QCOMPARE(state.phase(), Phase::Active);
        QVERIFY(!state.apply(Event::Registered));
        QCOMPARE(state.apply(Event::Notification), std::make_optional(UpdateKind::Changed));
        QCOMPARE(state.apply(Event::RegistrationFailed), std::make_optional(UpdateKind::Failed));
        QCOMPARE(state.phase(), Phase::Failed);
        QVERIFY(!state.apply(Event::Notification));
        QVERIFY(!state.apply(Event::RegistrationFailed));
        state.apply(Event::Close);
        QCOMPARE(state.phase(), Phase::Closing);
        QVERIFY(!state.apply(Event::Registered));
        QVERIFY(!state.apply(Event::RegistrationFailed));
        QCOMPARE(state.apply(Event::CleanupFinished), std::make_optional(UpdateKind::Closed));
        QCOMPARE(state.phase(), Phase::Closed);
        for (auto event : {Event::Registered, Event::RegistrationFailed, Event::Notification, Event::Close, Event::CleanupFinished, static_cast<Event>(255)}) {
            QVERIFY(!state.apply(event));
            QCOMPARE(state.phase(), Phase::Closed);
        }
        State closed_during_registration;
        closed_during_registration.apply(Event::Close);
        QVERIFY(!closed_during_registration.apply(Event::Registered));
        QVERIFY(!closed_during_registration.apply(Event::Close));
        QCOMPARE(closed_during_registration.apply(Event::CleanupFinished), std::make_optional(UpdateKind::Closed));
        State failed_registration;
        QCOMPARE(failed_registration.apply(Event::RegistrationFailed), std::make_optional(UpdateKind::Failed));
        QCOMPARE(failed_registration.phase(), Phase::Failed);
        State closed_active;
        closed_active.apply(Event::Registered); closed_active.apply(Event::Close);
        QCOMPARE(closed_active.phase(), Phase::Closing);
    }
    void observationsAndActionsBothProgress()
    {
        using namespace execution;
        ManualExecutor env;
        auto core_queue = env.executor().makeQueue(WorkerKind::Pool);
        std::vector<int> effects;
        const auto cleanup = qScopeGuard([&] { env.drain(); });
        const auto submit = [&](WorkerQueue& queue, int value) {
            return queue.post([&, value] { effects.push_back(value); });
        };
        QVERIFY(submit(env.core, 1));
        QVERIFY(submit(core_queue, 9));
        QVERIFY(submit(env.core, 2));
        QVERIFY(submit(env.core, 3));
        QVERIFY(submit(env.core, 4));
        env.drain();
        QCOMPARE(effects, std::vector<int>({1, 9, 2, 3, 4}));
        env.reject_core = true;
        QVERIFY(!submit(core_queue, 11));
        QVERIFY(submit(core_queue, 12));
        env.drain();
        QCOMPARE(effects, std::vector<int>({1, 9, 2, 3, 4, 12}));
        QVERIFY(env.quiescent());
    }
    void coreQueuesAreFairAndOutcomeConsumptionIsSeparate()
    {
        using namespace execution;
        ManualExecutor env;
        auto second = env.executor().makeQueue(WorkerKind::Pool);
        auto third = env.executor().makeQueue(WorkerKind::Pool);
        std::vector<int> effects, outcomes;
        const auto cleanup = qScopeGuard([&] { env.drain(); });
        const auto submit = [&](WorkerQueue& queue, int value) {
            return postTask(queue, env.outcomes)(MakeTask([&, value] {
                effects.push_back(value);
                return value * 10;
            }, [&](int result) { outcomes.push_back(result); }, {}));
        };
        QVERIFY(submit(env.core, 1));
        QVERIFY(submit(env.core, 2));
        QVERIFY(submit(second, 3));
        QVERIFY(submit(third, 4));
        QVERIFY(effects.empty());
        while (env.step(WorkerKind::Pool)) {}
        QCOMPARE(effects, std::vector<int>({1, 3, 4, 2}));
        QVERIFY(outcomes.empty());
        auto first = env.take(WorkerKind::Priority);
        QVERIFY(first);
        QVERIFY(outcomes.empty());
        first();
        QCOMPARE(outcomes, std::vector<int>({10}));
        env.drain();
        QCOMPARE(outcomes, std::vector<int>({10, 30, 40, 20}));
        QVERIFY(env.quiescent());
    }
    void rpcCanFinishWhileCoreIsHeldAndShutdownWorkRemainsAvailable()
    {
        using namespace execution;
        ManualExecutor env;
        auto core = env.executor().makeQueue(WorkerKind::Pool);
        auto rpc = env.executor().makeQueue(WorkerKind::Pool);
        auto control = env.executor().makeQueue(WorkerKind::Priority);
        auto utility = env.executor().makeQueue(WorkerKind::Priority);
        std::vector<int> effects, outcomes;
        int interrupted{0}, disposed{0};
        const auto drain = qScopeGuard([&] { while (env.step(WorkerKind::Pool)) {} env.drain(); });
        const auto submit = [&](WorkerQueue& queue, int value) {
            return postTask(queue, utility)(MakeTask([&, value] {
                effects.push_back(value);
                return value;
            }, [&](int result) { outcomes.push_back(result); }, {}));
        };
        QVERIFY(submit(core, 1));
        QVERIFY(submit(core, 2));
        QVERIFY(submit(rpc, 3));
        auto held = env.take(core);
        QVERIFY(held);
        QVERIFY(!env.hasWork(core));
        core.close();
        rpc.close();
        QVERIFY(!submit(core, 4));
        QVERIFY(control.post([&] { ++interrupted; }));
        QVERIFY(utility.post([&] { ++disposed; }));
        QVERIFY(env.step(control));
        QVERIFY(env.step(utility));
        QCOMPARE(interrupted, 1);
        QCOMPARE(disposed, 1);
        QVERIFY(effects.empty());
        QVERIFY(env.step(rpc));
        QVERIFY(!env.hasWork(rpc));
        held();
        QVERIFY(env.step(core));
        QCOMPARE(effects, std::vector<int>({3, 1, 2}));
        QVERIFY(outcomes.empty());
        env.drain();
        QCOMPARE(outcomes, effects);
        QVERIFY(env.turnsIdle());
    }
    void transportRejectionAndInvalidWorkAdmitNothing()
    {
        using namespace execution;
        ManualExecutor env;
        int effects{0}, outcomes{0};
        const auto finish = qScopeGuard([&] { env.drain(); });
        const auto submit = [&] {
            return postTask(env.core, env.outcomes)(MakeTask([&] { ++effects; }, [&] { ++outcomes; }, {}));
        };
        env.reject_core = true;
        QCOMPARE(submit().rejection, Rejection::Transport);
        QVERIFY(env.quiescent());
        QVERIFY(submit());
        QVERIFY(submit());
        env.drain();
        QCOMPARE(effects, 2);
        QCOMPARE(outcomes, 2);
        QVERIFY(!env.core.post({}));
        QVERIFY(env.quiescent());
        Executor executor{Executor::Config{}};
        auto invalid = executor.makeQueue(static_cast<WorkerKind>(255));
        QVERIFY(!invalid.post([&] { ++effects; }));
        executor.stopAndJoin();
        QCOMPARE(effects, 2);
    }
    void executionOutcomeAndObservationAreSeparate()
    {
        using namespace execution;
        ManualExecutor env;
        int effect{0}, domain{0}, observed{0};
        std::function<void()> callback;
        const auto cleanup = qScopeGuard([&] { env.drain(); });
        auto task = MakeTask([&] { effect = 7; return 9; }, [&](int result) {
            domain = result;
            callback = [&] { observed = domain; };
        }, {});
        const std::weak_ptr<TestTask> pending = task;
        QVERIFY(postTask(env.core, env.outcomes)(std::move(task)));
        QCOMPARE(effect, 0);
        QVERIFY(env.step(WorkerKind::Pool));
        QCOMPARE(effect, 7);
        QCOMPARE(domain, 0);
        QVERIFY(!pending.expired());
        env.core.close();
        QVERIFY(!env.core.post([] {}));
        QVERIFY(env.step(WorkerKind::Priority));
        QCOMPARE(domain, 9);
        QCOMPARE(observed, 0);
        QVERIFY(pending.expired());
        callback();
        QCOMPARE(observed, 9);
        QVERIFY(env.quiescent());
    }
    void rejectionExceptionAndFifo()
    {
        using namespace execution;
        ManualExecutor env;
        const auto submit = postTask(env.core, env.outcomes);
        int effects{0}, results{0}, failures{0};
        std::vector<int> order;
        const auto cleanup = qScopeGuard([&] { env.drain(); });
        env.reject_core = true;
        const auto rejected = submit(MakeTask([&] { ++effects; }, [&] { ++results; }, {}));
        QCOMPARE(rejected.rejection, Rejection::Transport);
        QVERIFY(env.quiescent());
        QVERIFY(submit(MakeTask([&]() -> int { ++effects; order.push_back(1); throw std::runtime_error("synthetic"); },
            [&](int) { ++results; }, [&](std::exception_ptr error) {
                QVERIFY(error);
                ++failures;
                order.push_back(3);
            })));
        QVERIFY(submit(MakeTask([&] { ++effects; order.push_back(2); }, [&] { ++results; order.push_back(4); }, {})));
        env.drain();
        QCOMPARE(effects, 2);
        QCOMPARE(results, 1);
        QCOMPARE(failures, 1);
        QCOMPARE(order, std::vector<int>({1, 2, 3, 4}));
        QVERIFY(env.quiescent());
        QVERIFY(submit(MakeTask([] { throw 1; }, [] {}, {})));
        env.drain();
        QVERIFY(env.quiescent());
    }
    void completionCanSubmitAnotherOwnedCommand()
    {
        using namespace execution;
        ManualExecutor env;
        const auto submit = postTask(env.core, env.outcomes);
        int effects{0}, outcomes{0};
        const auto cleanup = qScopeGuard([&] { env.drain(); });
        QVERIFY(submit(MakeTask([&] { ++effects; }, [&] {
            ++outcomes;
            QVERIFY(submit(MakeTask([&] { ++effects; }, [&] { ++outcomes; }, {})));
        }, {})));
        env.drain();
        QCOMPARE(effects, 2);
        QCOMPARE(outcomes, 2);
        QVERIFY(env.quiescent());
    }
    void ownedResultsAreReleasedAfterAccounting()
    {
        using namespace execution;
        ManualExecutor env;
        int released{0};
        const auto cleanup = qScopeGuard([&] { env.drain(); });
        struct Value { int& count; ~Value() { ++count; } };
        QVERIFY(postTask(env.core, env.outcomes)(MakeTask([&] { return std::make_unique<Value>(released); },
            [](std::unique_ptr<Value>) {}, {})));
        QVERIFY(env.step(WorkerKind::Pool));
        QCOMPARE(released, 0);
        QVERIFY(env.step(WorkerKind::Priority));
        QCOMPARE(released, 1);
        QVERIFY(env.quiescent());
    }
    void dropOffGuiSkipsEmptyTupleWithoutPosting()
    {
        using namespace execution;
        ManualExecutor env;
        const auto queue = std::make_shared<WorkerQueue>(env.executor().makeQueue(WorkerKind::Pool));
        const auto before = env.submissions(WorkerKind::Pool);
        DropOffGui(queue, std::tuple{std::shared_ptr<int>{}, std::vector<int>{}, std::optional<int>{}});
        QCOMPARE(env.submissions(WorkerKind::Pool), before);
        QVERIFY(env.quiescent());

        bool destroyed{false};
        struct Flag { bool& hit; ~Flag() { hit = true; } };
        DropOffGui(queue, std::tuple{std::shared_ptr<int>{}, std::make_shared<Flag>(destroyed)});
        QCOMPARE(env.submissions(WorkerKind::Pool), before + 1);
        QVERIFY(!destroyed);
        env.drain();
        QVERIFY(destroyed);
        QVERIFY(env.quiescent());
    }
};

BITCOINQML_REGISTER_QT_TEST(ExecutionTests)
#include <test_execution.moc>
