// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <interfaces/handler.h>
#include <interfaces/wallet.h>
#include <node/context.h>
#include <qml/backendexecutor.h>
#include <qml/wallethistoryrecoverycontroller.h>
#include <test/mocks/mocknode.h>
#include <test/mocks/mockwallet.h>

#include <QElapsedTimer>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSignalSpy>
#include <QThread>
#include <QTimer>
#include <QtTest/QtTest>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <stdexcept>
#include <thread>

namespace {
constexpr int TIMEOUT{5'000};
using State = WalletHistoryRecoveryController::State;
using wallet_history::Control;
using wallet_history::Outcome;
using wallet_history::Phase;
using wallet_history::Progress;
using wallet_history::Result;

struct Gate {
    QSemaphore entered;
    QSemaphore release;
    QSemaphore stop_watchdog;
    std::atomic_bool cancellation_seen{false};
    std::atomic_int calls{0};
    std::thread watchdog{[this] {
        if (!stop_watchdog.tryAcquire(1, TIMEOUT)) release.release();
    }};

    ~Gate()
    {
        stop_watchdog.release();
        watchdog.join();
    }
};
} // namespace

class WalletHistoryRecoveryControllerTests : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void cleanup();
    void unavailableBackendDoesNotStart();
    void terminalOutcomes_data();
    void terminalOutcomes();
    void waitingRetryKeepsGuiResponsive();
    void cancellationWinsOverLateSuccessAndCanRetry();
    void shutdownDrainsWithoutPublishingLateResult();
    void shutdownFromStartNotificationDoesNotPublishFailure();
    void destructionKeepsCompletionValidUntilWorkerExits();
    void failedWorkCanRetry();
    void unlockFailureKeepsPromptAndRetryClearsIt();
    void pushesProgressWithGranularSignalsAndCounters();
#ifdef BITCOIN_WALLET_HAS_PRUNED_HISTORY_RECOVERY
    void walletInterfaceAdapterForwardsProgressAndCancelToAbortRescan();
#endif
};

void WalletHistoryRecoveryControllerTests::cleanup()
{
    bool drained{false};
    BackendExecutor::shutdownAll(this, [&] { drained = true; });
    QTRY_VERIFY_WITH_TIMEOUT(drained, TIMEOUT);
}

void WalletHistoryRecoveryControllerTests::unavailableBackendDoesNotStart()
{
    WalletHistoryRecoveryController controller{WalletHistoryRecoveryController::Work{}};
    QSignalSpy finished{&controller, &WalletHistoryRecoveryController::finished};
    controller.start();
    QVERIFY(!controller.enabled());
    QVERIFY(!controller.active());
    QVERIFY(!controller.incomplete());
    QVERIFY(!controller.visible());
    QVERIFY(!controller.canCancel());
    QVERIFY(!controller.canRetry());
    QVERIFY(!controller.canUnlock());
    QVERIFY(controller.isDrained());
    QCOMPARE(controller.state(), State::Disabled);
    QCOMPARE(controller.stateName(), QStringLiteral("disabled"));
    QCOMPARE(finished.count(), 0);
    controller.shutdown();
    controller.start();
    QCOMPARE(finished.count(), 0);
}

void WalletHistoryRecoveryControllerTests::terminalOutcomes_data()
{
    QTest::addColumn<int>("outcome");
    QTest::addColumn<int>("expected_state");
    QTest::addColumn<QString>("expected_state_name");
    QTest::addColumn<bool>("enabled");
    QTest::addColumn<bool>("incomplete");
    QTest::addColumn<bool>("visible");
    QTest::addColumn<bool>("can_retry");
    QTest::newRow("complete") << int(Outcome::Complete) << int(State::Complete) << QStringLiteral("complete") << true << false << true << false;
    QTest::newRow("disabled") << int(Outcome::Disabled) << int(State::Disabled) << QStringLiteral("disabled") << false << false << false << false;
    QTest::newRow("failed") << int(Outcome::Failed) << int(State::Error) << QStringLiteral("error") << true << true << true << true;
}

void WalletHistoryRecoveryControllerTests::terminalOutcomes()
{
    QFETCH(int, outcome);
    QFETCH(int, expected_state);
    QFETCH(QString, expected_state_name);
    QFETCH(bool, enabled);
    QFETCH(bool, incomplete);
    QFETCH(bool, visible);
    QFETCH(bool, can_retry);
    WalletHistoryRecoveryController controller{[outcome](const std::shared_ptr<Control>&, std::optional<SecureString>) {
        return Result{Outcome(outcome), outcome == int(Outcome::Failed) ? "Block unavailable" : ""};
    }};
    QSignalSpy finished{&controller, &WalletHistoryRecoveryController::finished};
    controller.start();
    QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, TIMEOUT);
    QVERIFY(!controller.active());
    QCOMPARE(controller.state(), State(expected_state));
    QCOMPARE(controller.stateName(), expected_state_name);
    QCOMPARE(controller.enabled(), enabled);
    QCOMPARE(controller.incomplete(), incomplete);
    QCOMPARE(controller.visible(), visible);
    QCOMPARE(controller.canRetry(), can_retry);
    QCOMPARE(controller.errorText(), outcome == int(Outcome::Failed) ? QStringLiteral("Block unavailable") : QString{});
    if (outcome == int(Outcome::Complete)) {
        QCOMPARE(controller.progress(), 1.0);
        QVERIFY(!controller.indeterminate());
    }
    controller.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(controller.isDrained(), TIMEOUT);
}

void WalletHistoryRecoveryControllerTests::waitingRetryKeepsGuiResponsive()
{
    const auto gui_thread = QThread::currentThread();
    auto calls = std::make_shared<std::atomic_int>(0);
    auto off_gui = std::make_shared<std::atomic_bool>(true);
    WalletHistoryRecoveryController controller{[calls, off_gui, gui_thread](const std::shared_ptr<Control>& control, std::optional<SecureString>) {
        if (QThread::currentThread() == gui_thread) *off_gui = false;
        if (++*calls == 1) {
            control->update({Phase::WaitingForFilters});
            return Result{Outcome::Retry, {}};
        }
        return Result{Outcome::Complete, {}};
    }};
    QSignalSpy finished{&controller, &WalletHistoryRecoveryController::finished};
    controller.start();
    controller.start();
    QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, TIMEOUT);
    QCOMPARE(calls->load(), 1);
    QCOMPARE(controller.state(), State::WaitingForFilters);
    QCOMPARE(controller.stateName(), QStringLiteral("waiting-filters"));
    QVERIFY(!controller.active());
    QVERIFY(controller.enabled());
    QVERIFY(controller.incomplete());
    QVERIFY(controller.indeterminate());
    QVERIFY(controller.canCancel());
    QVERIFY(!controller.canRetry());
    int heartbeats{0};
    QTimer heartbeat;
    connect(&heartbeat, &QTimer::timeout, this, [&] { ++heartbeats; });
    heartbeat.start(0);
    QTRY_VERIFY_WITH_TIMEOUT(heartbeats > 2, TIMEOUT);
    QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 2, TIMEOUT);
    QCOMPARE(calls->load(), 2);
    QVERIFY(off_gui->load());
    QCOMPARE(controller.state(), State::Complete);
    QVERIFY(!controller.incomplete());
    controller.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(controller.isDrained(), TIMEOUT);
}

void WalletHistoryRecoveryControllerTests::cancellationWinsOverLateSuccessAndCanRetry()
{
    auto gate = std::make_shared<Gate>();
    const auto release = qScopeGuard([gate] { gate->release.release(); });
    WalletHistoryRecoveryController controller{[gate](const std::shared_ptr<Control>& control, std::optional<SecureString>) {
        if (++gate->calls == 1) {
            Progress p;
            p.phase = Phase::Scanning;
            p.current = 5;
            p.total = 10;
            p.scanned_blocks = 5;
            p.total_blocks = 10;
            control->update(p);
            gate->entered.release();
            gate->release.acquire();
            gate->cancellation_seen = control->cancelled.load();
        }
        return Result{Outcome::Complete, {}};
    }};
    QSignalSpy finished{&controller, &WalletHistoryRecoveryController::finished};
    controller.start();
    QTRY_VERIFY_WITH_TIMEOUT(gate->entered.available() > 0, TIMEOUT);
    QTRY_COMPARE_WITH_TIMEOUT(controller.progress(), 0.5, TIMEOUT);
    QElapsedTimer cancellation;
    cancellation.start();
    controller.cancel();
    QVERIFY(cancellation.elapsed() < TIMEOUT / 2);
    QCOMPARE(controller.state(), State::Cancelled);
    QCOMPARE(controller.stateName(), QStringLiteral("cancelled"));
    QVERIFY(controller.active());
    QVERIFY(controller.incomplete());
    QVERIFY(controller.canRetry());
    QVERIFY(!controller.canCancel());
    controller.retry();
    QCOMPARE(gate->calls.load(), 1);
    bool responsive{false};
    QTimer::singleShot(0, &controller, [&] { responsive = true; });
    QTRY_VERIFY_WITH_TIMEOUT(responsive, TIMEOUT);
    gate->release.release();
    QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, TIMEOUT);
    QVERIFY(gate->cancellation_seen.load());
    QVERIFY(!controller.active());
    QVERIFY(controller.incomplete());
    QCOMPARE(controller.state(), State::Cancelled);
    controller.retry();
    QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 2, TIMEOUT);
    QCOMPARE(gate->calls.load(), 2);
    QCOMPARE(controller.state(), State::Complete);
    QVERIFY(!controller.incomplete());
    controller.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(controller.isDrained(), TIMEOUT);
}

void WalletHistoryRecoveryControllerTests::shutdownDrainsWithoutPublishingLateResult()
{
    auto gate = std::make_shared<Gate>();
    const auto release = qScopeGuard([gate] { gate->release.release(); });
    WalletHistoryRecoveryController controller{[gate](const std::shared_ptr<Control>& control, std::optional<SecureString>) {
        ++gate->calls;
        Progress p;
        p.phase = Phase::Downloading;
        p.current = 1;
        p.total = 3;
        control->update(p);
        gate->entered.release();
        gate->release.acquire();
        gate->cancellation_seen = control->cancelled.load();
        return Result{Outcome::Complete, {}};
    }};
    QSignalSpy finished{&controller, &WalletHistoryRecoveryController::finished};
    QSignalSpy drained{&controller, &WalletHistoryRecoveryController::drained};
    controller.start();
    QTRY_VERIFY_WITH_TIMEOUT(gate->entered.available() > 0, TIMEOUT);
    QTRY_COMPARE_WITH_TIMEOUT(controller.state(), State::Downloading, TIMEOUT);
    QElapsedTimer stopping;
    stopping.start();
    controller.shutdown();
    QVERIFY(stopping.elapsed() < TIMEOUT / 2);
    controller.shutdown();
    bool responsive{false};
    QTimer::singleShot(0, &controller, [&] { responsive = true; });
    QTRY_VERIFY_WITH_TIMEOUT(responsive, TIMEOUT);
    QVERIFY(!controller.isDrained());
    QCOMPARE(drained.count(), 0);
    QCOMPARE(finished.count(), 0);
    gate->release.release();
    QTRY_COMPARE_WITH_TIMEOUT(drained.count(), 1, TIMEOUT);
    QVERIFY(controller.isDrained());
    QVERIFY(gate->cancellation_seen.load());
    QVERIFY(!controller.active());
    QCOMPARE(finished.count(), 0);
    QVERIFY(controller.state() != State::Complete);
    controller.start();
    controller.retry();
    controller.unlockAndRetry(QStringLiteral("unused"));
    QCOMPARE(gate->calls.load(), 1);
}

void WalletHistoryRecoveryControllerTests::shutdownFromStartNotificationDoesNotPublishFailure()
{
    auto calls = std::make_shared<std::atomic_int>(0);
    WalletHistoryRecoveryController controller{[calls](const std::shared_ptr<Control>&, std::optional<SecureString>) {
        ++*calls;
        return Result{Outcome::Complete, {}};
    }};
    QSignalSpy finished{&controller, &WalletHistoryRecoveryController::finished};
    bool stopping{false};
    connect(&controller, &WalletHistoryRecoveryController::activeChanged, this, [&] {
        if (!stopping && controller.active()) {
            stopping = true;
            controller.shutdown();
        }
    });
    controller.start();
    QVERIFY(stopping);
    QTRY_VERIFY_WITH_TIMEOUT(controller.isDrained(), TIMEOUT);
    QCOMPARE(calls->load(), 0);
    QCOMPARE(finished.count(), 0);
    QVERIFY(controller.completion().valid());
    QVERIFY(controller.completion().wait_for(std::chrono::milliseconds{0}) == std::future_status::ready);
}

void WalletHistoryRecoveryControllerTests::destructionKeepsCompletionValidUntilWorkerExits()
{
    auto gate = std::make_shared<Gate>();
    const auto release = qScopeGuard([gate] { gate->release.release(); });
    auto controller = std::make_unique<WalletHistoryRecoveryController>(
        [gate](const std::shared_ptr<Control>& control, std::optional<SecureString>) -> Result {
            gate->entered.release();
            gate->release.acquire();
            gate->cancellation_seen = control->cancelled.load();
            throw std::runtime_error{"Worker exited after cancellation"};
        });
    bool published{false};
    connect(controller.get(), &WalletHistoryRecoveryController::finished, this, [&] { published = true; });
    controller->start();
    const auto completion = controller->completion();
    QVERIFY(completion.valid());
    QTRY_VERIFY_WITH_TIMEOUT(gate->entered.available() > 0, TIMEOUT);
    QVERIFY(completion.wait_for(std::chrono::milliseconds{0}) == std::future_status::timeout);
    QElapsedTimer destroying;
    destroying.start();
    controller.reset();
    QVERIFY(destroying.elapsed() < TIMEOUT / 2);
    bool responsive{false};
    QTimer::singleShot(0, this, [&] { responsive = true; });
    QTRY_VERIFY_WITH_TIMEOUT(responsive, TIMEOUT);
    QVERIFY(completion.wait_for(std::chrono::milliseconds{0}) == std::future_status::timeout);
    QVERIFY(!published);
    gate->release.release();
    QTRY_VERIFY_WITH_TIMEOUT(completion.wait_for(std::chrono::milliseconds{0}) == std::future_status::ready, TIMEOUT);
    QVERIFY(gate->cancellation_seen.load());
    completion.get();
    bool drained{false};
    BackendExecutor::shutdownAll(this, [&] { drained = true; });
    QTRY_VERIFY_WITH_TIMEOUT(drained, TIMEOUT);
    QVERIFY(!published);
}

void WalletHistoryRecoveryControllerTests::failedWorkCanRetry()
{
    auto calls = std::make_shared<std::atomic_int>(0);
    WalletHistoryRecoveryController controller{[calls](const std::shared_ptr<Control>&, std::optional<SecureString>) {
        if (++*calls == 1) throw std::runtime_error{"Peer unavailable"};
        return Result{Outcome::Complete, {}};
    }};
    QSignalSpy finished{&controller, &WalletHistoryRecoveryController::finished};
    controller.start();
    QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, TIMEOUT);
    QCOMPARE(controller.state(), State::Error);
    QCOMPARE(controller.stateName(), QStringLiteral("error"));
    QCOMPARE(controller.errorText(), QStringLiteral("Peer unavailable"));
    QVERIFY(controller.incomplete());
    QVERIFY(controller.canRetry());
    QVERIFY(!controller.canCancel());
    controller.retry();
    QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 2, TIMEOUT);
    QCOMPARE(controller.state(), State::Complete);
    QVERIFY(controller.errorText().isEmpty());
    QVERIFY(!controller.incomplete());
    QVERIFY(!controller.canRetry());
    controller.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(controller.isDrained(), TIMEOUT);
}

void WalletHistoryRecoveryControllerTests::unlockFailureKeepsPromptAndRetryClearsIt()
{
    WalletHistoryRecoveryController controller{[](const std::shared_ptr<Control>& control, std::optional<SecureString> passphrase) {
        if (!passphrase) {
            Progress p;
            p.phase = Phase::WaitingForWallet;
            p.needs_unlock = true;
            control->update(p);
            return Result{Outcome::Retry, {}};
        }
        if (*passphrase != SecureString{"correct"}) {
            Progress p;
            p.phase = Phase::WaitingForWallet;
            p.needs_unlock = true;
            control->update(p);
            return Result{Outcome::Failed, "The wallet password is incorrect."};
        }
        Progress p;
        p.phase = Phase::Rescanning;
        p.current = 1;
        p.total = 1;
        control->update(p);
        return Result{Outcome::Complete, {}};
    }};
    QSignalSpy finished{&controller, &WalletHistoryRecoveryController::finished};
    controller.start();
    QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, TIMEOUT);
    QCOMPARE(controller.state(), State::WaitingForWallet);
    QVERIFY(controller.needsUnlock());
    QVERIFY(controller.canUnlock());
    QVERIFY(controller.canCancel());
    QVERIFY(!controller.canRetry());
    QVERIFY(controller.incomplete());
    controller.unlockAndRetry(QStringLiteral("incorrect"));
    QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 2, TIMEOUT);
    QCOMPARE(controller.state(), State::Error);
    QVERIFY(controller.needsUnlock());
    QVERIFY(controller.canUnlock());
    QVERIFY(!controller.canRetry());
    QVERIFY(!controller.errorText().isEmpty());
    controller.unlockAndRetry(QStringLiteral("correct"));
    QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 3, TIMEOUT);
    QCOMPARE(controller.state(), State::Complete);
    QVERIFY(!controller.needsUnlock());
    QVERIFY(!controller.canUnlock());
    QVERIFY(!controller.incomplete());
    QVERIFY(controller.errorText().isEmpty());
    controller.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(controller.isDrained(), TIMEOUT);
}

void WalletHistoryRecoveryControllerTests::pushesProgressWithGranularSignalsAndCounters()
{
    auto gate = std::make_shared<Gate>();
    const auto release = qScopeGuard([gate] { gate->release.release(); });
    auto step2_ready = std::make_shared<QSemaphore>();
    auto step2_go = std::make_shared<QSemaphore>();
    const auto release_step2 = qScopeGuard([step2_go] { step2_go->release(); });

    WalletHistoryRecoveryController controller{[gate, step2_ready, step2_go](const std::shared_ptr<Control>& control, std::optional<SecureString>) {
        Progress p;
        p.phase = Phase::Scanning;
        p.current = 250;
        p.total = 1000;
        p.scanned_blocks = 250;
        p.total_blocks = 1000;
        control->update(p);
        gate->entered.release();
        gate->release.acquire();

        p.current = 750;
        p.scanned_blocks = 750;
        p.matched_blocks = 4;
        p.downloaded_blocks = 2;
        p.rescanned_blocks = 1;
        control->update(p);
        step2_ready->release();
        step2_go->acquire();
        return Result{Outcome::Complete, {}};
    }};

    QSignalSpy state_spy{&controller, &WalletHistoryRecoveryController::stateChanged};
    QSignalSpy incomplete_spy{&controller, &WalletHistoryRecoveryController::incompleteChanged};
    QSignalSpy actions_spy{&controller, &WalletHistoryRecoveryController::actionsChanged};
    QSignalSpy progress_spy{&controller, &WalletHistoryRecoveryController::progressChanged};
    QSignalSpy finished_spy{&controller, &WalletHistoryRecoveryController::finished};

    controller.start();
    QTRY_VERIFY_WITH_TIMEOUT(gate->entered.available() > 0, TIMEOUT);
    QTRY_COMPARE_WITH_TIMEOUT(controller.scannedBlocks(), 250, TIMEOUT);
    QCOMPARE(controller.state(), State::Scanning);
    QCOMPARE(controller.totalBlocks(), 1000);
    QCOMPARE(controller.progress(), 0.25);

    const int state_before = state_spy.count();
    const int incomplete_before = incomplete_spy.count();
    const int actions_before = actions_spy.count();
    const int progress_before = progress_spy.count();

    gate->release.release();
    QTRY_VERIFY_WITH_TIMEOUT(step2_ready->available() > 0, TIMEOUT);
    QTRY_COMPARE_WITH_TIMEOUT(controller.scannedBlocks(), 750, TIMEOUT);

    // Pure progress update must emit progressChanged without churning state/incomplete/actions.
    QVERIFY(progress_spy.count() > progress_before);
    QCOMPARE(state_spy.count(), state_before);
    QCOMPARE(incomplete_spy.count(), incomplete_before);
    QCOMPARE(actions_spy.count(), actions_before);
    QCOMPARE(controller.matchedBlocks(), 4);
    QCOMPARE(controller.downloadedBlocks(), 2);
    QCOMPARE(controller.rescannedBlocks(), 1);
    QCOMPARE(controller.progress(), 0.75);

    step2_go->release();
    QTRY_COMPARE_WITH_TIMEOUT(finished_spy.count(), 1, TIMEOUT);
    QCOMPARE(controller.state(), State::Complete);
    controller.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(controller.isDrained(), TIMEOUT);
}

#ifdef BITCOIN_WALLET_HAS_HISTORY_RECOVERY_CONTROLLER
void WalletHistoryRecoveryControllerTests::walletInterfaceAdapterForwardsProgressAndCancelToAbortRescan()
{
    class AdapterNode final : public MockNode {
    public:
        node::NodeContext node_context;
        node::NodeContext* context() override { return &node_context; }
    } node;

    struct AdapterWallet final : public StubWallet {
        interfaces::HistoryRecoveryState state{};
        interfaces::HistoryRecoveryChangedFn callback;
        int start_calls{0};
        int cancel_calls{0};
        int retry_calls{0};

        void emitState(interfaces::HistoryRecoveryState next)
        {
            state = std::move(next);
            if (callback) callback(state);
        }

        interfaces::HistoryRecoveryState getHistoryRecoveryState() override { return state; }

        std::unique_ptr<interfaces::Handler> handleHistoryRecoveryChanged(interfaces::HistoryRecoveryChangedFn fn) override
        {
            callback = std::move(fn);
            return interfaces::MakeCleanupHandler([this] { callback = {}; });
        }

        void startHistoryRecovery() override
        {
            ++start_calls;
            emitState(interfaces::HistoryRecoveryState{
                .phase = interfaces::HistoryRecoveryPhase::Downloading,
                .current = 1,
                .total = 4,
                .scanned_blocks = 500,
                .total_blocks = 500,
                .matched_blocks = 4,
                .downloaded_blocks = 1,
                .rescanned_blocks = 1,
                .started = true,
                .active = true,
                .incomplete = true,
            });
        }

        void cancelHistoryRecovery() override
        {
            ++cancel_calls;
            emitState(interfaces::HistoryRecoveryState{
                .phase = interfaces::HistoryRecoveryPhase::Cancelled,
                .started = true,
                .active = false,
                .incomplete = true,
            });
        }

        void retryHistoryRecovery() override
        {
            ++retry_calls;
            emitState(interfaces::HistoryRecoveryState{
                .phase = interfaces::HistoryRecoveryPhase::Complete,
                .current = 1,
                .total = 1,
                .scanned_blocks = 500,
                .total_blocks = 500,
                .matched_blocks = 4,
                .downloaded_blocks = 4,
                .rescanned_blocks = 4,
                .started = true,
                .active = false,
                .incomplete = false,
            });
        }
    };

    auto wallet = std::make_shared<AdapterWallet>();
    WalletHistoryRecoveryController controller{&node, wallet, QStringLiteral("poc-wallet")};
    QSignalSpy finished_spy{&controller, &WalletHistoryRecoveryController::finished};

    controller.start();
    QCOMPARE(wallet->start_calls, 1);
    QTRY_COMPARE_WITH_TIMEOUT(controller.state(), State::Downloading, TIMEOUT);
    QCOMPARE(controller.scannedBlocks(), 500);
    QCOMPARE(controller.matchedBlocks(), 4);
    QCOMPARE(controller.downloadedBlocks(), 1);
    QCOMPARE(controller.rescannedBlocks(), 1);

    controller.cancel();
    QCOMPARE(wallet->cancel_calls, 1);
    QTRY_COMPARE_WITH_TIMEOUT(finished_spy.count(), 1, TIMEOUT);
    QCOMPARE(controller.state(), State::Cancelled);
    QVERIFY(!controller.active());

    controller.retry();
    QCOMPARE(wallet->retry_calls, 1);
    QTRY_COMPARE_WITH_TIMEOUT(controller.state(), State::Complete, TIMEOUT);
    QVERIFY(!controller.incomplete());

    controller.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(controller.isDrained(), TIMEOUT);
}
#endif

#ifdef BITCOINQML_NO_TEST_MAIN
#include <test/qt_test_registry.h>
BITCOINQML_REGISTER_QT_TEST(WalletHistoryRecoveryControllerTests)
#else
QTEST_MAIN(WalletHistoryRecoveryControllerTests)
#endif
#include "test_wallethistoryrecoverycontroller.moc"
