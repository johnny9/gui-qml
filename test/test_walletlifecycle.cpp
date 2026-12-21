// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/walletlifecycle.h>
#include <qml/walletopening.h>
#include <qml/walletloading.h>
#include <test/mocks/manualexecutor.h>
#include <test/mocks/mockwallet.h>
#include <test/mocks/walletsession.h>
#include <test/qt_test_registry.h>

#include <util/string.h>

#include <QtTest/QtTest>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <stdexcept>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <iterator>
#include <deque>
#include <mutex>
#include <thread>

namespace {
using execution::WorkerKind;
using Queue = execution::WorkerKind;
using walletlifecycle::UpdateKind;

struct Probe {
    mutable std::mutex mutex;
    std::optional<Queue> queue_kind;
    std::vector<std::pair<std::string, std::optional<Queue>>> names, destroyed;
    std::vector<std::optional<Queue>> registrations, captures, disconnects, unload_subscriptions, unload_disconnects;
    std::function<void()> during_name;
    std::vector<size_t> destroyed_before_disconnect;

    std::optional<Queue> swapQueueKind(std::optional<Queue> next)
    {
        std::lock_guard lock{mutex};
        return std::exchange(queue_kind, next);
    }
};

class TrackedWallet final : public StubWallet
{
public:
    std::unique_ptr<interfaces::Handler> handleUnload(UnloadFn) override {
        {
            std::lock_guard lock{m_probe->mutex};
            m_probe->unload_subscriptions.push_back(m_probe->queue_kind);
        }
        return interfaces::MakeCleanupHandler([probe = m_probe] {
            std::lock_guard lock{probe->mutex};
            probe->unload_disconnects.push_back(probe->queue_kind);
        });
    }
    TrackedWallet(std::shared_ptr<Probe> probe, std::string name) : m_probe(std::move(probe)), m_name(std::move(name)) {}
    ~TrackedWallet() override {
        std::lock_guard lock{m_probe->mutex};
        m_probe->destroyed.emplace_back(m_name, m_probe->queue_kind);
    }
    std::string getWalletName() override {
        std::function<void()> hook;
        {
            std::lock_guard lock{m_probe->mutex};
            m_probe->names.emplace_back(m_name, m_probe->queue_kind);
            hook = std::exchange(m_probe->during_name, {});
        }
        if (hook) hook();
        return m_name;
    }
private:
    const std::shared_ptr<Probe> m_probe;
    const std::string m_name;
};

struct Fixture {
    explicit Fixture(std::function<uint64_t()> incoming_stamp = {})
    {
        const auto capture = [this] {
            {
                std::lock_guard lock{probe->mutex};
                probe->captures.push_back(probe->queue_kind);
            }
            if (capture_failure) throw std::runtime_error("synthetic capture failure");
            if (during_capture) during_capture();
            std::vector<std::unique_ptr<interfaces::Wallet>> wallets;
            if (invalid_snapshot) { wallets.emplace_back(); return wallets; }
            wallets.reserve(wallet_list.size());
            for (const auto& name : wallet_list) wallets.push_back(wallet(name));
            return wallets;
        };
        owner = std::make_shared<walletlifecycle::LoadSubscription>(&executor,
            [this](walletlifecycle::LoadSubscription::Callback fn) {
                {
                    std::lock_guard lock{probe->mutex};
                    probe->registrations.push_back(probe->queue_kind);
                }
                callback = std::move(fn);
                if (during_registration) during_registration();
                if (registration_missing) return std::unique_ptr<interfaces::Handler>{};
                return interfaces::MakeCleanupHandler([this] {
                    std::lock_guard lock{probe->mutex};
                    probe->disconnects.push_back(probe->queue_kind);
                    probe->destroyed_before_disconnect.push_back(probe->destroyed.size());
                });
            }, capture, [this](walletlifecycle::Update update) { publications.push_back(update); }, std::move(incoming_stamp));
    }
    ~Fixture()
    {
        if (owner) owner->dispose();
        drain();
        executor.stopAndJoin();
    }
    std::unique_ptr<interfaces::Wallet> wallet(const std::string& name) { return std::make_unique<TrackedWallet>(probe, name); }

    struct Turn {
        Queue queue_kind;
        uint64_t id;
        std::function<void()> work;
    };

    bool step(Queue queue_kind)
    {
        std::function<void()> work;
        {
            std::lock_guard lock{mutex};
            auto& pending = turns(queue_kind);
            if (pending.empty()) return false;
            auto turn = std::move(pending.front());
            pending.pop_front();
            trace.push_back("run:" + util::ToString(turn.id));
            work = std::move(turn.work);
        }
        const auto previous = probe->swapQueueKind(queue_kind);
        const auto restore = qScopeGuard([&] { probe->swapQueueKind(previous); });
        auto& before_work = queue_kind == WorkerKind::Pool ? before_core : before_utility;
        if (before_work) std::exchange(before_work, {})();
        work();
        return true;
    }
    void drain() { while (step(WorkerKind::Pool) || step(WorkerKind::Control)) {} }
    bool quiescent() { return pendingCount() == 0; }
    size_t pendingCount()
    {
        std::lock_guard lock{mutex};
        return core.size() + utility.size();
    }
    std::vector<QJsonObject> pendingHeads()
    {
        std::lock_guard lock{mutex};
        std::vector<QJsonObject> heads;
        for (const auto* turns : {&core, &utility}) {
            if (turns->empty()) continue;
            const auto& turn = turns->front();
            const int phase = turn.queue_kind == WorkerKind::Pool ? 0 : 1;
            heads.push_back({{"kind", "turn"}, {"lane", static_cast<int>(turn.queue_kind)},
                {"phase", phase}, {"task", QString::number(static_cast<qulonglong>(turn.id))}});
        }
        return heads;
    }
    void notify(const std::string& name)
    {
        const auto previous = probe->swapQueueKind(WorkerKind::Pool);
        const auto restore = qScopeGuard([&] { probe->swapQueueKind(previous); });
        callback(wallet(name));
    }
    int count(UpdateKind kind) const
    {
        return std::count_if(publications.begin(), publications.end(), [kind](auto update) { return update.kind == kind; });
    }
    std::mutex mutex;
    std::deque<Turn> core, utility;
    uint64_t next_turn{0};
    std::vector<std::string> trace;
    bool reject_core{false};
    std::function<void()> before_core, before_utility, after_core_dispatch;

    std::deque<Turn>& turns(Queue queue_kind) { return queue_kind == WorkerKind::Pool ? core : utility; }

    execution::Executor executor{execution::Executor::StrandDispatch{
        [this](execution::StrandId strand, Queue queue_kind, std::function<void()> work) {
            // LoadSubscription creates m_core (strand 1, Pool), m_utility (strand 2, Pool),
            // and m_outcomes (strand 3, Control). Route m_utility to the utility/Control test
            // lane so cleanup can be stepped independently of m_core.
            const Queue lane = (queue_kind == WorkerKind::Pool && strand == execution::StrandId{2})
                ? WorkerKind::Control : queue_kind;
            bool accept;
            {
                std::lock_guard lock{mutex};
                const auto id = ++next_turn;
                accept = lane != WorkerKind::Pool || !std::exchange(reject_core, false);
                trace.push_back(std::string{accept ? "post:" : "reject:"} + util::ToString(id));
                if (accept) turns(lane).push_back({lane, id, std::move(work)});
            }
            if (lane == WorkerKind::Pool && after_core_dispatch) std::exchange(after_core_dispatch, {})();
            return accept;
        }}};
    std::shared_ptr<Probe> probe{std::make_shared<Probe>()};
    std::shared_ptr<walletlifecycle::LoadSubscription> owner;
    walletlifecycle::LoadSubscription::Callback callback;
    std::function<void()> during_registration, during_capture;
    std::vector<std::string> wallet_list;
    std::vector<walletlifecycle::Update> publications;
    bool capture_failure{false}, registration_missing{false}, invalid_snapshot{false};
};

// The generator chooses only a posted worker dispatch. Each WorkerQueue
// controls its own work. Replay checks the original dispatch and its lane.
struct ScheduleRun {
    QJsonArray script;
    QString error;
    int ready{0}, failed{0}, disposed{0}, registrations{0}, disconnects{0};
    std::vector<int> effects, outcomes;
    bool quiescent{false}, backend_off_gui{true};
    std::vector<std::string> transport;
};

ScheduleRun RunLifecycleSchedule(uint32_t seed, bool inline_callback, bool capture_failure,
                                 const std::optional<QJsonArray>& replay = {})
{
    Fixture f;
    ScheduleRun result;
    f.wallet_list = {"DO_NOT_TRACE_schedule_wallet"};
    f.capture_failure = capture_failure;
    if (inline_callback) f.during_registration = [&] { f.notify("DO_NOT_TRACE_inline_callback"); };
    if (!f.owner->start()) { result.error = QStringLiteral("initial submitted refused"); return result; }
    auto effects = f.executor.makeQueue(WorkerKind::Pool);
    auto outcomes = f.executor.makeQueue(WorkerKind::Control);
    const auto finish = qScopeGuard([&] { f.owner->dispose(); f.drain(); });
    for (int value : {1, 2}) {
        if (!effects.post([&, value] {
            result.effects.push_back(value);
            QVERIFY(outcomes.post([&, value] { result.outcomes.push_back(value); }));
        })) {
            result.error = QStringLiteral("independent Core submission refused"); return result;
        }
    }
    auto utility = f.executor.makeQueue(WorkerKind::Control);
    if (!utility.post([] {})) {
        result.error = QStringLiteral("independent Utility submission refused"); return result;
    }
    std::unique_ptr<walletlifecycle::LoadSubscription::PendingLoad> pending;
    bool closed{false}, claimed{false}, notified{false};
    // This guard releases a retained handoff BEFORE Fixture's destructor drains.
    const auto release = qScopeGuard([&] { pending.reset(); });
    const auto candidates = [&] {
        auto choices = f.pendingHeads();
        if (!closed) {
            choices.push_back({{"kind", "close"}});
            if (f.callback && !notified) choices.push_back({{"kind", "notify"}});
            if (!claimed && f.count(UpdateKind::Ready)) choices.push_back({{"kind", "claim"}});
        }
        if (pending) choices.push_back({{"kind", "release"}});
        return choices;
    };
    constexpr size_t MAX_STEPS{96};
    for (size_t step{0}; step < MAX_STEPS; ++step) {
        if (closed && !pending && f.quiescent()) break;
        auto choices = candidates();
        if (choices.empty()) { result.error = QStringLiteral("nonquiescent state has no legal turn"); break; }
        QJsonObject action;
        if (replay) {
            if (step >= static_cast<size_t>(replay->size()) || !replay->at(static_cast<qsizetype>(step)).isObject()) {
                result.error = QStringLiteral("record ends before physical quiescence"); break;
            }
            action = replay->at(static_cast<qsizetype>(step)).toObject();
            if (std::find(choices.begin(), choices.end(), action) == choices.end()) {
                result.error = QStringLiteral("recorded action is not currently legal"); break;
            }
        } else {
            // Stable arithmetic is specified here, independent of library RNGs.
            seed = static_cast<uint32_t>((uint64_t{seed} * 1664525 + 1013904223) & 0xffffffffULL);
            action = choices[(seed >> 8) % choices.size()];
            // Bound external lifetime without inventing a backend deadline.
            if (step == 32 && !closed) action = {{"kind", "close"}};
        }
        result.script.append(action);
        const auto kind = action.value("kind").toString();
        if (kind == "turn") {
            if (!f.step(static_cast<Queue>(action.value("lane").toInt()))) {
                result.error = QStringLiteral("selected legal turn did not execute"); break;
            }
        } else if (kind == "close") {
            closed = true;
            f.owner->dispose();
        } else if (kind == "notify") {
            notified = true;
            f.notify("DO_NOT_TRACE_queued_callback");
        } else if (kind == "claim") {
            claimed = true;
            pending = f.owner->takeInitial();
            if (!pending) { result.error = QStringLiteral("ready original handoff was unavailable"); break; }
        } else if (kind == "release") {
            pending.reset();
        }
        if (closed && pending && !f.probe->disconnects.empty()) {
            result.error = QStringLiteral("parent disconnected before original presentation lease retired"); break;
        }
    }
    if (result.error.isEmpty() && replay && result.script.size() != replay->size())
        result.error = QStringLiteral("record contains actions after quiescence");
    result.quiescent = closed && !pending && f.quiescent();
    if (result.error.isEmpty() && !result.quiescent) result.error = QStringLiteral("bounded schedule did not quiesce");
    result.ready = f.count(UpdateKind::Ready); result.failed = f.count(UpdateKind::Failed);
    result.disposed = f.count(UpdateKind::Closed);
    result.registrations = static_cast<int>(f.probe->registrations.size());
    result.disconnects = static_cast<int>(f.probe->disconnects.size());
    for (const auto& entry : f.probe->destroyed)
        result.backend_off_gui &= entry.second == WorkerKind::Pool || entry.second == WorkerKind::Control;
    for (const auto& queue_kind : f.probe->disconnects) result.backend_off_gui &= queue_kind == WorkerKind::Control;
    result.transport = f.trace;
    return result;
}

struct PhysicalProbe {
    QThread* gui{QThread::currentThread()};
    QSemaphore entered, release, ready, disposed, initial_disposed, changed;
    std::atomic_bool registration_off_gui{false}, metadata_off_gui{true}, destruction_off_gui{true}, notification_off_gui{true};
    std::atomic_int captures{0}, disconnects{0}, destroyed{0}, gui_publications{0};
    std::atomic_bool disconnect_off_gui{false}, drained{false}, heartbeat{false};
    walletlifecycle::LoadSubscription::Callback callback;
};

class PhysicalWallet final : public StubWallet
{
public:
    std::unique_ptr<interfaces::Handler> handleUnload(UnloadFn) override { return interfaces::MakeCleanupHandler([] {}); }
    PhysicalWallet(std::shared_ptr<PhysicalProbe> probe, std::string name) : m_probe(std::move(probe)), m_name(std::move(name)) {}
    ~PhysicalWallet() override
    {
        if (QThread::currentThread() == m_probe->gui) m_probe->destruction_off_gui = false;
        ++m_probe->destroyed;
    }
    std::string getWalletName() override
    {
        if (QThread::currentThread() == m_probe->gui) m_probe->metadata_off_gui = false;
        return m_name;
    }
private:
    const std::shared_ptr<PhysicalProbe> m_probe;
    const std::string m_name;
};
} // namespace

class WalletLifecycleTests : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void generatedLegalSchedulesReplayOriginalLifetimeOracles_data()
    {
        QTest::addColumn<uint32_t>("seed"); QTest::addColumn<bool>("inline_callback");
        for (uint32_t seed : {1U, 2U, 3U, 5U, 8U, 13U, 21U, 34U}) {
            for (bool callback : {false, true}) {
                const QByteArray tag = QByteArray::number(seed) + (callback ? "-registration-callback" : "-snapshot");
                QTest::newRow(tag.constData()) << seed << callback;
            }
        }
    }
    void generatedLegalSchedulesReplayOriginalLifetimeOracles()
    {
        QFETCH(uint32_t, seed); QFETCH(bool, inline_callback);
        const auto first = RunLifecycleSchedule(seed, inline_callback, false);
        qInfo().noquote() << QJsonDocument{QJsonObject{{"seed", static_cast<qint64>(seed)},
            {"inline_callback", inline_callback}, {"script", first.script}}}.toJson(QJsonDocument::Compact);
        QVERIFY2(first.error.isEmpty(), qPrintable(first.error)); QVERIFY(first.quiescent);
        QCOMPARE(first.disposed, 1); QCOMPARE(first.disconnects, first.registrations);
        QVERIFY(first.backend_off_gui); QCOMPARE(first.failed, 0); QVERIFY(first.ready <= 1);
        QCOMPARE(first.effects, std::vector<int>({1, 2})); QCOMPARE(first.outcomes, std::vector<int>({1, 2}));
        for (const auto& event : first.transport) QVERIFY(event.find("DO_NOT_TRACE") == std::string::npos);
        // Replay uses the saved actions, not the seed, and checks every task/phase.
        const auto recorded = QJsonDocument::fromJson(QJsonDocument{first.script}.toJson(QJsonDocument::Compact)).array();
        QCOMPARE(recorded, first.script);
        const auto again = RunLifecycleSchedule(0, inline_callback, false, recorded);
        QVERIFY2(again.error.isEmpty(), qPrintable(again.error)); QCOMPARE(again.script, first.script);
        QCOMPARE(again.transport, first.transport); QCOMPARE(again.ready, first.ready);
        QCOMPARE(again.disposed, 1); QCOMPARE(again.disconnects, first.disconnects);
        QCOMPARE(again.effects, first.effects); QCOMPARE(again.outcomes, first.outcomes);
        QVERIFY(again.backend_off_gui); QVERIFY(again.quiescent);
    }
    void recordedProducerFailureReplaysTheSameIndependentOracle()
    {
        // This is the existing real capture-port exception, not a fake ledger or
        // an injected post-state. Search bounded legal schedules that reach
        // capture before retirement, recording production-queue choices.
        std::optional<ScheduleRun> failure;
        for (uint32_t seed{1}; seed <= 64; ++seed) {
            auto candidate = RunLifecycleSchedule(seed, false, true);
            if (candidate.error.isEmpty() && candidate.failed == 1) { failure = std::move(candidate); break; }
        }
        QVERIFY(failure); QVERIFY(failure->quiescent); QCOMPARE(failure->ready, 0);
        QCOMPARE(failure->disposed, 1); QCOMPARE(failure->disconnects, failure->registrations);
        QVERIFY(failure->backend_off_gui);
        qInfo().noquote() << QJsonDocument{QJsonObject{{"producer", "capture-exception"},
            {"failed_oracle", "ready-count-equals-one"}, {"script", failure->script}}}.toJson(QJsonDocument::Compact);
        const auto recorded = QJsonDocument::fromJson(QJsonDocument{failure->script}.toJson(QJsonDocument::Compact)).array();
        QCOMPARE(recorded, failure->script);
        const auto replay = RunLifecycleSchedule(0, false, true, recorded);
        QVERIFY2(replay.error.isEmpty(), qPrintable(replay.error)); QCOMPARE(replay.transport, failure->transport);
        // Independent original captureFailureOwnsOneTerminalFailureAndDisconnect
        // oracle: no Ready, one Failed, one Retired, all handlers released.
        QCOMPARE(replay.ready, 0); QCOMPARE(replay.failed, 1); QCOMPARE(replay.disposed, 1);
        QCOMPARE(replay.disconnects, replay.registrations); QVERIFY(replay.backend_off_gui); QVERIFY(replay.quiescent);
        // Negative control: removing the actual producer fault cannot reproduce
        // this failed readiness oracle with the identical recorded schedule.
        const auto healthy = RunLifecycleSchedule(0, false, false, failure->script);
        QVERIFY(!healthy.error.isEmpty() || healthy.failed != replay.failed || healthy.ready != replay.ready);
    }
    void replayRejectsUnrecordedOrIllegalTurns_data()
    {
        QTest::addColumn<QString>("mutation");
        for (const auto& mutation : {"unknown-task", "wrong-phase", "later-key-turn", "truncated", "extra-turn"})
            QTest::newRow(mutation) << QString::fromLatin1(mutation);
    }
    void replayRejectsUnrecordedOrIllegalTurns()
    {
        QFETCH(QString, mutation);
        const auto original = RunLifecycleSchedule(8, true, false);
        QVERIFY2(original.error.isEmpty(), qPrintable(original.error)); QVERIFY(!original.script.isEmpty());
        auto altered = original.script;
        if (mutation == "truncated") altered.removeAt(altered.size() - 1);
        else if (mutation == "extra-turn") altered.append(QJsonObject{{"kind", "close"}});
        else if (mutation == "later-key-turn") {
            auto first = std::find_if(altered.begin(), altered.end(), [](const auto& value) {
                const auto turn = value.toObject();
                return turn.value("kind") == "turn" && turn.value("lane").toInt() == static_cast<int>(WorkerKind::Pool);
            });
            QVERIFY(first != altered.end());
            auto later = std::find_if(std::next(first), altered.end(), [&](const auto& value) {
                const auto turn = value.toObject();
                return turn.value("kind") == "turn" && turn.value("lane").toInt() == static_cast<int>(WorkerKind::Pool)
                    && turn.value("task") != first->toObject().value("task");
            });
            QVERIFY(later != altered.end());
            *first = *later;
        } else {
            auto turn = std::find_if(altered.begin(), altered.end(), [](const auto& value) { return value.toObject().value("kind") == "turn"; });
            QVERIFY(turn != altered.end()); auto action = turn->toObject();
            if (mutation == "unknown-task") action.insert("task", QStringLiteral("18446744073709551615"));
            else action.insert("phase", -1);
            *turn = action;
        }
        const auto replay = RunLifecycleSchedule(0, true, false, altered);
        QVERIFY2(!replay.error.isEmpty(), "a changed or incomplete trace must never silently generate a replacement schedule");
    }
    void delayedOlderNativeCallbackCannotReplaceANewerHandle()
    {
        QSemaphore first_entered, release_first;
        std::atomic_uint64_t stamp{0};
        Fixture f{[&] {
            const auto current = ++stamp;
            if (current == 1) { first_entered.release(); release_first.acquire(); }
            return current;
        }};
        QVERIFY(f.owner->start()); f.drain();
        auto older = f.wallet("same");
        std::thread first{[&] { f.callback(std::move(older)); }};
        const auto join = qScopeGuard([&] { release_first.release(); if (first.joinable()) first.join(); });
        QVERIFY(first_entered.tryAcquire(1, 10'000));
        f.notify("same"); f.drain();
        QCOMPARE(f.probe->destroyed.size(), size_t{0});
        release_first.release(); first.join();
        f.drain();
        QCOMPARE(f.probe->destroyed.size(), size_t{1});
        QCOMPARE(f.probe->destroyed.front().second, std::optional<Queue>{WorkerKind::Pool});
        auto pending = f.owner->takeNotifications();
        QVERIFY(pending); QCOMPARE(pending->entries.size(), size_t{1});
        QCOMPARE(pending->entries.front().incoming_sequence, uint64_t{2});
        QCOMPARE(pending->entries.front().name, std::string{"same"});
        pending.reset(); f.drain(); f.owner->dispose(); f.drain();
        QCOMPARE(f.probe->destroyed.size(), size_t{2});
        QCOMPARE(f.count(UpdateKind::Closed), 1);
    }
    void unavailableIngressIdentityAndRejectedContextFailClosed_data()
    {
        QTest::addColumn<int>("failure");
        QTest::newRow("stamp-capacity") << 0;
        QTest::newRow("stamp-exception") << 1;
        QTest::newRow("context-adapter-rejected") << 2;
    }
    void unavailableIngressIdentityAndRejectedContextFailClosed()
    {
        QFETCH(int, failure);
        Fixture f{[failure]() -> uint64_t {
            if (failure == 1) throw std::runtime_error{"Synthetic native clock failure"};
            return 0;
        }};
        QVERIFY(f.owner->start()); f.drain();
        if (failure == 2) f.owner->rejectNotificationContext();
        else f.notify("must-not-be-adopted");
        // The producer has failed, while its queued Control outcome has not
        // yet retired it. A new command must not capture a fresh origin.
        QVERIFY(!f.owner->setNotificationContext("before-failure-delivery", true, 2));
        f.drain();
        QVERIFY(!f.owner->takeNotifications());
        QCOMPARE(f.count(UpdateKind::Failed), 1); QCOMPARE(f.count(UpdateKind::Closed), 1);
        QCOMPARE(f.publications.back().reason, failure == 1 ? walletlifecycle::FailureReason::Backend : walletlifecycle::FailureReason::QueueFull);
        QVERIFY(!f.owner->setNotificationContext("late-origin", true, 3));
        QVERIFY(f.quiescent());
    }
    void contextRetentionRacingRetirementPublishesOnlyRetirement_data()
    {
        QTest::addColumn<bool>("failure");
        QTest::newRow("retire-during-retention") << false;
        QTest::newRow("fail-during-retention") << true;
    }
    void contextRetentionRacingRetirementPublishesOnlyRetirement()
    {
        QFETCH(bool, failure);
        Fixture f; QVERIFY(f.owner->start()); f.drain();
        QVERIFY(f.owner->setNotificationContext("previous-command", true, 8));
        // Replacing the previous context queues its destruction on Utility.
        // Retire at that handoff and verify a later capture cannot reopen it.
        f.before_utility = [&] {
            if (failure) f.owner->rejectNotificationContext();
            else f.owner->dispose();
        };
        QVERIFY(f.owner->setNotificationContext("original-command", true, 9));
        QVERIFY(f.step(WorkerKind::Control));
        QVERIFY(!f.owner->setNotificationContext("late-command", true, 10));
        f.drain();
        QCOMPARE(f.count(UpdateKind::Closed), 1); QCOMPARE(f.count(UpdateKind::Changed), 0);
        QVERIFY(f.quiescent());
    }
    void throwingContextReservationReportsFailureWithoutRetainingTheOrigin()
    {
        Fixture f; QVERIFY(f.owner->start()); f.drain();
        const auto origin = std::make_shared<int>(4);
        const auto failure = [&] {
            const auto capture_origin = [origin]() -> std::shared_ptr<void> {
                if (*origin == 4) throw std::runtime_error{"Synthetic notification context capture failure"};
                return origin;
            };
            try { f.owner->setNotificationContext("original-command", true, 4, capture_origin()); }
            catch (const std::runtime_error&) { f.owner->rejectNotificationContext(); }
        };
        failure();
        QVERIFY(!f.owner->setNotificationContext("original-command", true, 4, origin));
        f.drain();
        QCOMPARE(origin.use_count(), 1);
        QCOMPARE(f.count(UpdateKind::Failed), 1); QCOMPARE(f.count(UpdateKind::Closed), 1);
        QVERIFY(f.quiescent());
    }
    void lateRefreshContinuationCannotReopenStoppingOrFailedOwner_data()
    {
        QTest::addColumn<bool>("failure");
        QTest::newRow("close-before-continuation") << false;
        QTest::newRow("failure-before-continuation") << true;
    }
    void lateRefreshContinuationCannotReopenStoppingOrFailedOwner()
    {
        QFETCH(bool, failure);
        Fixture f; QVERIFY(f.owner->start()); f.drain();
        if (failure) f.callback({}); else f.owner->dispose();
        const auto before = f.pendingCount();
        // Resume a continuation that had passed its producer-side check before
        // close/failure. The real admission entry must reject it without work.
        f.owner->requestScan();
        QCOMPARE(f.pendingCount(), before);
        f.drain();
        QCOMPARE(f.count(UpdateKind::Ready), 1); QCOMPARE(f.count(UpdateKind::Changed), 0);
        QCOMPARE(f.count(UpdateKind::Failed), failure ? 1 : 0);
        QCOMPARE(f.count(UpdateKind::Closed), 1); QCOMPARE(f.probe->captures.size(), size_t{1});
        QVERIFY(f.quiescent());
    }
    void retirementDuringRefreshAdmissionPreservesOwnedOutcomes_data()
    {
        QTest::addColumn<bool>("accept");
        QTest::newRow("accepted-before-close") << true;
        QTest::newRow("rejected-during-close") << false;
    }
    void retirementDuringRefreshAdmissionPreservesOwnedOutcomes()
    {
        QFETCH(bool, accept);
        Fixture f; QVERIFY(f.owner->start()); f.drain();
        if (!accept) f.reject_core = true;
        std::thread stopper;
        const auto join = qScopeGuard([&] { if (stopper.joinable()) stopper.join(); });
        f.after_core_dispatch = [&] {
            stopper = std::thread{[&] { f.owner->dispose(); }};
            // Core dispatch is held while the retirement fence closes.
            QVERIFY(QTest::qWaitFor([&] { return f.owner->m_stopping.load(); }, 5000));
        };
        f.notify("closing"); stopper.join(); f.drain();
        QCOMPARE(f.count(UpdateKind::Changed), 0); QCOMPARE(f.count(UpdateKind::Failed), 0);
        QCOMPARE(f.count(UpdateKind::Closed), 1); QCOMPARE(f.probe->captures.size(), size_t{1});
        QVERIFY(f.probe->names.empty()); QCOMPARE(f.probe->destroyed.size(), size_t{1});
        QCOMPARE(f.probe->destroyed.front().second, std::optional<Queue>{WorkerKind::Control});
        QVERIFY(f.quiescent());
    }
    void retirementBetweenCleanupReservationAndRegistration()
    {
        Fixture f;
        f.after_core_dispatch = [&] { f.owner->dispose(); };
        QVERIFY(f.owner->start());
        QCOMPARE(f.owner->start().rejection, execution::Rejection::Closed);
        f.drain();
        QVERIFY(f.probe->registrations.empty()); QVERIFY(f.probe->captures.empty());
        QCOMPARE(f.count(UpdateKind::Ready), 0); QCOMPARE(f.count(UpdateKind::Closed), 1);
        QVERIFY(f.quiescent());
    }
    void handoffAdmissionRacesRetainEveryHandle_data()
    {
        QTest::addColumn<int>("boundary");
        QTest::newRow("close-after-parent-lease") << 0;
        QTest::newRow("close-after-disposal-reservation") << 1;
        QTest::newRow("close-after-disposal-lease") << 2;
    }
    void handoffAdmissionRacesRetainEveryHandle()
    {
        QFETCH(int, boundary);
        Fixture f; f.wallet_list = {"never-exposed"};
        QVERIFY(f.owner->start()); f.drain();
        std::unique_ptr<walletlifecycle::LoadSubscription::PendingLoad> pending;
        if (boundary == 0) {
            f.owner->dispose();
        } else {
            pending = f.owner->takeInitial();
            QVERIFY(pending && pending->entries.size() == 1);
            if (boundary == 1) f.owner->dispose();
            else {
                f.before_utility = [&] { f.owner->dispose(); };
                pending.reset();
            }
        }
        QVERIFY(!f.owner->takeInitial());
        QVERIFY(f.probe->destroyed.empty());
        pending.reset();
        f.drain();
        QCOMPARE(f.count(UpdateKind::Closed), 1);
        QCOMPARE(f.count(UpdateKind::Failed), 0);
        QCOMPARE(f.probe->destroyed.size(), size_t{1});
        QCOMPARE(f.probe->destroyed.front().second, std::optional<Queue>{WorkerKind::Control});
        QVERIFY(f.quiescent());
    }
    void callbackRetirementAfterItsLeaseDisposesBeforeCleanup()
    {
        std::function<void()> during_ingress;
        Fixture f{[&] {
            if (during_ingress) std::exchange(during_ingress, {})();
            return 1;
        }};
        QVERIFY(f.owner->start()); f.drain();
        during_ingress = [&] { f.owner->dispose(); };
        f.notify("retired-in-callback");
        QCOMPARE(f.probe->destroyed.size(), size_t{1});
        QCOMPARE(f.probe->destroyed.front().second, std::optional<Queue>{WorkerKind::Pool});
        f.drain(); QCOMPARE(f.count(UpdateKind::Changed), 0);
        QCOMPARE(f.count(UpdateKind::Closed), 1); QVERIFY(f.quiescent());
    }
    void repeatedFailureBeforeControlConsumptionCoalesces()
    {
        Fixture f; QVERIFY(f.owner->start()); f.drain();
        f.callback({}); f.callback({}); f.notify("after-failure-fence");
        QVERIFY(!f.owner->takeInitial());
        f.drain();
        QCOMPARE(f.count(UpdateKind::Failed), 1); QCOMPARE(f.count(UpdateKind::Closed), 1);
        QCOMPARE(f.probe->destroyed.size(), size_t{1});
        QCOMPARE(f.probe->captures.size(), size_t{1}); QVERIFY(f.quiescent());
    }
    void initialClaimWaitsForRegistrationOutcome()
    {
        Fixture f; f.wallet_list = {"initial"};
        QVERIFY(f.owner->start()); QVERIFY(f.step(WorkerKind::Pool));
        QVERIFY(!f.owner->takeInitial());
        f.drain(); auto pending = f.owner->takeInitial();
        QVERIFY(pending); QCOMPARE(pending->entries.front().name, std::string{"initial"});
        pending.reset(); f.owner->dispose(); f.drain(); QVERIFY(f.quiescent());
    }
    void notificationDuringMetadataOwnsANewScanAfterTheCurrentOutcome()
    {
        Fixture f; QVERIFY(f.owner->start()); f.drain();
        f.probe->during_name = [&] { f.notify("second"); };
        f.notify("first"); f.drain();
        auto pending = f.owner->takeNotifications(); QVERIFY(pending);
        QCOMPARE(pending->entries.size(), size_t{2});
        QCOMPARE(f.probe->captures.size(), size_t{1});
        QCOMPARE(f.probe->names.size(), size_t{2});
        QCOMPARE(f.count(UpdateKind::Changed), 1);
        pending.reset(); f.owner->dispose(); f.drain(); QVERIFY(f.quiescent());
    }
    void retirementAfterDispatchBeforeScanStartsCannotPublish()
    {
        Fixture f; QVERIFY(f.owner->start()); f.drain();
        f.before_core = [&] { f.owner->dispose(); };
        f.notify("retired-before-scan-body"); f.drain();
        QVERIFY(f.probe->names.empty());
        QCOMPARE(f.count(UpdateKind::Changed), 0); QCOMPARE(f.count(UpdateKind::Closed), 1);
        QCOMPARE(f.probe->destroyed.front().second, std::optional<Queue>{WorkerKind::Control});
        QVERIFY(f.quiescent());
    }
    void missingPortsAreRejected_data()
    {
        QTest::addColumn<int>("missing");
        for (int i{0}; i < 4; ++i) QTest::newRow(QByteArray::number(i).constData()) << i;
    }
    void missingPortsAreRejected()
    {
        QFETCH(int, missing);
        ManualExecutor env;
        auto* executor = &env.executor();
        walletlifecycle::LoadSubscription::Register registration = [](auto) { return interfaces::MakeCleanupHandler([] {}); };
        walletlifecycle::LoadSubscription::Capture capture = [] { return std::vector<std::unique_ptr<interfaces::Wallet>>{}; };
        walletlifecycle::LoadSubscription::Notify notify = [](auto) {};
        if (missing == 0) executor = nullptr;
        if (missing == 1) registration = {};
        if (missing == 2) capture = {};
        if (missing == 3) notify = {};
        bool rejected{false};
        try { walletlifecycle::LoadSubscription owner{executor, registration, capture, notify}; }
        catch (const std::invalid_argument&) { rejected = true; }
        QVERIFY(rejected);
        QVERIFY(env.quiescent());
    }
    void repeatedStartAndLateCallbackCannotResurrectSubscription()
    {
        Fixture f;
        QVERIFY(f.owner->start());
        QCOMPARE(f.owner->start().rejection, execution::Rejection::Invalid);
        f.drain();
        f.owner->dispose(); f.drain();
        QCOMPARE(f.owner->start().rejection, execution::Rejection::Closed);
        f.owner.reset();
        f.notify("after-owner-loss");
        QCOMPARE(f.count(UpdateKind::Ready), 1);
        QCOMPARE(f.count(UpdateKind::Closed), 1);
        QCOMPARE(f.probe->destroyed.size(), size_t{1});
        QCOMPARE(f.probe->destroyed.front().second, std::optional<Queue>{WorkerKind::Pool});
        QVERIFY(f.quiescent());
    }
    void invalidSnapshotFailsAndDisconnectsProducer()
    {
        Fixture f; f.invalid_snapshot = true;
        QVERIFY(f.owner->start()); f.drain();
        QCOMPARE(f.count(UpdateKind::Ready), 0);
        QCOMPARE(f.count(UpdateKind::Failed), 1);
        QCOMPARE(f.count(UpdateKind::Closed), 1);
        QCOMPARE(f.probe->disconnects.size(), size_t{1});
        QVERIFY(f.quiescent());
    }
    void nullNotificationOwnsFailureWithoutRecapture()
    {
        Fixture f;
        QVERIFY(f.owner->start()); f.drain();
        f.callback({}); f.drain();
        QCOMPARE(f.count(UpdateKind::Failed), 1);
        QCOMPARE(f.count(UpdateKind::Closed), 1);
        QCOMPARE(f.probe->captures.size(), size_t{1});
        QCOMPARE(f.publications.back().reason, walletlifecycle::FailureReason::Backend);
        QVERIFY(f.quiescent());
    }
    void rejectedRegistrationOwnsFailure()
    {
        Fixture f; f.reject_core = true;
        QCOMPARE(f.owner->start().rejection, execution::Rejection::Transport);
        f.drain();
        QVERIFY(f.probe->registrations.empty()); QVERIFY(f.probe->captures.empty());
        QCOMPARE(f.count(UpdateKind::Failed), 1);
        QCOMPARE(f.count(UpdateKind::Closed), 1);
        QVERIFY(f.quiescent());
    }
    void rejectedRefreshHasAnOwnedTerminalOutcome()
    {
        Fixture f;
        QVERIFY(f.owner->start()); f.drain();
        f.reject_core = true;
        f.notify("rejected-refresh"); f.drain();
        QCOMPARE(f.probe->captures.size(), size_t{1});
        QCOMPARE(f.count(UpdateKind::Failed), 1);
        QCOMPARE(f.count(UpdateKind::Closed), 1);
        QCOMPARE(f.probe->destroyed.size(), size_t{1});
        QCOMPARE(f.probe->destroyed.front().second, std::optional<Queue>{WorkerKind::Control});
        QVERIFY(f.quiescent());
    }
    void schedulerClosureFencesProducerBeforeCleanupExecutes()
    {
        Fixture f;
        QVERIFY(f.owner->start()); f.drain();
        f.owner->dispose();
        f.notify("after-fence"); f.drain();
        QCOMPARE(f.count(UpdateKind::Changed), 0);
        QCOMPARE(f.count(UpdateKind::Closed), 1);
        QCOMPARE(f.probe->destroyed.front().second, std::optional<Queue>{WorkerKind::Pool});
        QVERIFY(f.quiescent());
    }
    void repeatedNotificationsKeepOnePendingPublication()
    {
        Fixture f;
        QVERIFY(f.owner->start()); f.drain();
        for (int i{0}; i < 256; ++i) { f.notify("same-wallet"); f.drain(); }
        QCOMPARE(f.count(UpdateKind::Changed), 1);
        QCOMPARE(f.probe->destroyed.size(), size_t{255});
        auto pending = f.owner->takeNotifications();
        QVERIFY(pending); QCOMPARE(pending->entries.size(), size_t{1});
        pending.reset(); f.drain();
        QCOMPARE(f.count(UpdateKind::Changed), 2);
        auto empty = f.owner->takeNotifications();
        QVERIFY(empty); QVERIFY(empty->entries.empty());
        f.notify("new-wallet"); f.drain();
        QCOMPARE(f.count(UpdateKind::Changed), 3);
        auto next = f.owner->takeNotifications();
        QVERIFY(next); QCOMPARE(next->entries.front().name, std::string{"new-wallet"});
        next.reset(); f.drain();
    }
    void preAddNotificationMustNotClaimACompleteCatalog()
    {
        Fixture f;
        QVERIFY(f.owner->start()); f.drain();
        for (int i{0}; i < 64; ++i) {
            const auto name = std::string{"committed-"} + util::ToString(i);
            f.notify(name);                 // Core NotifyWalletLoaded.
            f.wallet_list.push_back(name);      // Core AddWallet completes.
            f.drain();
        }
        f.notify("pending-add");           // Producer pauses after Notify returns.
        f.drain();                         // Another worker captures the catalog.
        f.wallet_list.emplace_back("pending-add"); // AddWallet commits with no later notification.
        bool observed{false};
        size_t claimed{0};
        for (;;) {
            auto pending = f.owner->takeNotifications();
            if (!pending || pending->entries.empty()) break;
            for (const auto& entry : pending->entries) { observed |= entry.name == "pending-add"; ++claimed; }
            pending.reset(); f.drain();
        }
        QVERIFY2(observed, "The notification handle must preserve the pre-AddWallet discovery");
        QCOMPARE(claimed, size_t{65});
        QCOMPARE(f.count(UpdateKind::Failed), 0);
        QCOMPARE(f.probe->captures.size(), size_t{1});
        f.owner->dispose(); f.drain();
        QVERIFY(f.quiescent());
    }
    void announcedWalletsRemainModelStateWithoutRecapture()
    {
        Fixture f;
        QVERIFY(f.owner->start()); f.drain();
        for (int i{0}; i < 96; ++i) {
            const auto name = std::string{"wallet-"} + util::ToString(i);
            f.notify(name);
            f.wallet_list.push_back(name);
            f.drain();
        }
        QCOMPARE(f.probe->captures.size(), size_t{1});
        QCOMPARE(f.count(UpdateKind::Failed), 0);
        QCOMPARE(f.count(UpdateKind::Changed), 1);
        QCOMPARE(f.pendingCount(), size_t{0});
        size_t presented{0};
        for (;;) {
            auto pending = f.owner->takeNotifications();
            QVERIFY(pending);
            if (pending->entries.empty()) break;
            QVERIFY(pending->entries.size() <= 16);
            presented += pending->entries.size();
            pending.reset(); f.drain();
        }
        QCOMPARE(presented, size_t{96});
        QCOMPARE(f.probe->captures.size(), size_t{1});
        QCOMPARE(f.probe->destroyed.size(), size_t{96});
        QCOMPARE(f.probe->unload_subscriptions.size(), size_t{96});
        QCOMPARE(f.probe->unload_disconnects, std::vector<std::optional<Queue>>(96, WorkerKind::Control));
        f.owner->dispose(); f.drain();
        QVERIFY(f.quiescent());
    }
    void realCallbackConcurrentWithInitialCaptureKeepsItsRefresh()
    {
        const auto probe = std::make_shared<PhysicalProbe>();
        execution::Executor executor{execution::Executor::Config{}};
        auto owner = std::make_shared<walletlifecycle::LoadSubscription>(&executor,
            [probe](walletlifecycle::LoadSubscription::Callback callback) {
                probe->registration_off_gui = QThread::currentThread() != probe->gui;
                probe->callback = std::move(callback);
                return interfaces::MakeCleanupHandler([probe] {
                    probe->disconnect_off_gui = QThread::currentThread() != probe->gui;
                    ++probe->disconnects;
                });
            }, [probe] {
                ++probe->captures;
                probe->entered.release(); probe->release.acquire();
                std::vector<std::unique_ptr<interfaces::Wallet>> wallets;
                wallets.push_back(std::make_unique<PhysicalWallet>(probe, "initial"));
                return wallets;
            }, [probe](walletlifecycle::Update update) {
                if (QThread::currentThread() == probe->gui) probe->notification_off_gui = false;
                if (update.kind == UpdateKind::Ready) probe->ready.release();
                if (update.kind == UpdateKind::InitialLoad) probe->initial_disposed.release();
                if (update.kind == UpdateKind::Changed) probe->changed.release();
            });
        QSemaphore drained;
        owner->whenClosed([&] { drained.release(); });
        const auto cleanup = qScopeGuard([&] { probe->release.release(); owner->dispose(); drained.acquire(); });
        QVERIFY(owner->start());
        QVERIFY(probe->entered.tryAcquire(1, 5000));
        // Core owns the producer thread; it can enter ingress while the
        // executor's capture is held. Joining follows the completed callback.
        QSemaphore callback_finished;
        std::thread producer{[probe, &callback_finished] {
            probe->callback(std::make_unique<PhysicalWallet>(probe, "concurrent"));
            callback_finished.release();
        }};
        const bool callback_done = callback_finished.tryAcquire(1, 5000);
        if (!callback_done) probe->release.release();
        producer.join();
        QVERIFY(callback_done);
        probe->release.release();
        QVERIFY(probe->ready.tryAcquire(1, 5000));
        auto initial = owner->takeInitial();
        QVERIFY(initial); QCOMPARE(initial->entries.size(), size_t{1});
        QCOMPARE(initial->entries.front().name, std::string{"initial"});
        initial.reset();
        QVERIFY(probe->initial_disposed.tryAcquire(1, 5000));
        QVERIFY(probe->changed.tryAcquire(1, 5000));
        auto changed = owner->takeNotifications();
        QVERIFY(changed);
        QCOMPARE(changed->entries.size(), size_t{1});
        QCOMPARE(changed->entries.front().name, std::string{"concurrent"});
        changed.reset(); owner->dispose();
        QTRY_COMPARE(drained.available(), 1);
        QCOMPARE(probe->captures.load(), 1);
        QCOMPARE(probe->disconnects.load(), 1);
        QCOMPARE(probe->destroyed.load(), 2);
        QVERIFY(probe->registration_off_gui && probe->metadata_off_gui && probe->disconnect_off_gui && probe->destruction_off_gui && probe->notification_off_gui);
    }
    void realRegistrationCanBeRetiredWhileBlockedWithoutBlockingGui()
    {
        const auto probe = std::make_shared<PhysicalProbe>();
        execution::Executor executor{execution::Executor::Config{}};
        auto owner = std::make_shared<walletlifecycle::LoadSubscription>(&executor,
            [probe](walletlifecycle::LoadSubscription::Callback callback) {
                probe->registration_off_gui = QThread::currentThread() != probe->gui;
                callback(std::make_unique<PhysicalWallet>(probe, "inline"));
                probe->entered.release(); probe->release.acquire();
                return interfaces::MakeCleanupHandler([probe] {
                    probe->disconnect_off_gui = QThread::currentThread() != probe->gui;
                    ++probe->disconnects;
                });
            }, [probe] { ++probe->captures; return std::vector<std::unique_ptr<interfaces::Wallet>>{}; },
            [probe](walletlifecycle::Update update) {
                if (QThread::currentThread() == probe->gui) probe->notification_off_gui = false;
                if (update.kind == UpdateKind::Closed) probe->disposed.release();
            });
        QSemaphore drained;
        owner->whenClosed([&] { drained.release(); });
        const auto cleanup = qScopeGuard([&] { probe->release.release(); owner->dispose(); drained.acquire(); });
        QVERIFY(owner->start());
        QVERIFY(probe->entered.tryAcquire(1, 5000));
        owner->dispose();
        QTimer::singleShot(0, this, [probe] { probe->heartbeat = true; });
        QTRY_VERIFY(probe->heartbeat.load());
        QCOMPARE(drained.available(), 0); QCOMPARE(probe->disposed.available(), 0);
        probe->release.release();
        QTRY_COMPARE(drained.available(), 1);
        QCOMPARE(probe->disposed.available(), 1);
        QCOMPARE(probe->captures.load(), 0);
        QCOMPARE(probe->disconnects.load(), 1);
        QCOMPARE(probe->destroyed.load(), 1);
        QVERIFY(probe->registration_off_gui && probe->disconnect_off_gui && probe->destruction_off_gui && probe->notification_off_gui);
    }

    void stoppingQueuedScanReleasesTheNotificationWhileCoreIsBlocked()
    {
        ManualExecutor scheduler;
        const auto probe = std::make_shared<PhysicalProbe>();
        std::atomic_bool metadata_read{false};
        auto owner = std::make_shared<walletlifecycle::LoadSubscription>(&scheduler.executor(),
            [probe](walletlifecycle::LoadSubscription::Callback callback) {
                probe->callback = std::move(callback);
                return interfaces::MakeCleanupHandler([probe] { ++probe->disconnects; });
            }, [] { return std::vector<std::unique_ptr<interfaces::Wallet>>{}; },
            [probe](walletlifecycle::Update update) {
                if (update.kind == UpdateKind::Ready) probe->ready.release();
                if (update.kind == UpdateKind::Changed) probe->changed.release();
                if (update.kind == UpdateKind::Closed) probe->disposed.release();
            }, std::function<uint64_t()>{}, [&](interfaces::Wallet&) {
                metadata_read = true;
                return std::string{"queued"};
            });
        bool drained{false};
        owner->whenClosed([&] { drained = true; });
        QVERIFY(owner->start());
        scheduler.drain();
        QCOMPARE(probe->ready.available(), 1);
        // Deliver a load notification so the scan is queued on Core, then stop
        // before that Core turn runs.
        probe->callback(std::make_unique<PhysicalWallet>(probe, "queued"));
        auto held_scan = scheduler.take(WorkerKind::Pool);
        QVERIFY(held_scan);
        QCOMPARE(owner->settlementThrough(owner->notificationSequence()), walletlifecycle::LoadSubscription::Settlement::Pending);
        owner->dispose();
        // Cleanup on m_utility completes on its own Pool strand without executing the held scan.
        while (scheduler.step(WorkerKind::Pool) || scheduler.step(WorkerKind::Control)) {}
        QVERIFY(drained);
        QCOMPARE(probe->disposed.available(), 1);
        QCOMPARE(probe->disconnects.load(), 1);
        QCOMPARE(probe->destroyed.load(), 1);
        held_scan();
        scheduler.drain();
        QVERIFY(!metadata_read);
        QCOMPARE(probe->changed.available(), 0);
    }
    void claimedNotificationKeepsTheOriginalUnloadReceipt()
    {
        const auto clock = std::make_shared<walletopening::NativeEventClock>();
        const auto observed = std::make_shared<walletloading::LoadWatcher>(clock);
        Fixture fixture{[clock] { return clock->next(); }};
        QVERIFY(fixture.owner->start());
        fixture.drain();
        QVERIFY(fixture.owner->setNotificationContext({}, false, 0, {}, observed));
        fixture.notify("same-name");
        fixture.drain();
        auto pending = fixture.owner->takeNotifications();
        QVERIFY(pending && pending->entries.size() == 1);
        const auto& source = pending->entries.front().wallet;
        const auto original = source->status()->unloaded;
        const std::weak_ptr<walletloading::ObservedLoad> carrier{source};
        std::unique_ptr<interfaces::Handler> handler;
        auto wallet = source->take(handler);
        QVERIFY(wallet && handler);
        QVERIFY(!source->take(handler));

        auto opening = MakeWalletSession(fixture.executor, [] {}, walletopening::NativeEvents{clock, original});
        QVERIFY(opening->start(wallet, handler));
        QVERIFY(!wallet && !handler);
        pending.reset();
        fixture.drain();
        QVERIFY(carrier.expired());
        QVERIFY(fixture.probe->destroyed.empty());

        walletopening::NativeEvents{clock, original}.observeUnload();
        opening->dispose();
        bool stopped{false};
        opening->stop(false, [&] { stopped = true; });
        fixture.drain();
        QVERIFY(stopped);
        QCOMPARE(fixture.probe->destroyed.size(), size_t{1});
        QVERIFY(fixture.probe->destroyed.front().second == WorkerKind::Control);

        fixture.notify("same-name");
        fixture.drain();
        const auto matched_load = observed->find("same-name", [](interfaces::Wallet&) -> QString {
            throw std::logic_error("An already described load must use its own receipt");
        });
        QVERIFY(!matched_load.wallet);
        QCOMPARE(matched_load.events.unloaded.get(), original.get());
        QVERIFY(matched_load.events.unloaded->load() > 0);
    }

    void initialWalletHandoffTransfersOwnershipOnlyAfterRetirementAdmission()
    {
        const auto probe = std::make_shared<PhysicalProbe>();
        execution::Executor executor{execution::Executor::Config{}};
        auto subscription = std::make_shared<walletlifecycle::LoadSubscription>(&executor,
            [](walletlifecycle::LoadSubscription::Callback) { return interfaces::MakeCleanupHandler([] {}); },
            [probe] {
                std::vector<std::unique_ptr<interfaces::Wallet>> wallets;
                wallets.push_back(std::make_unique<PhysicalWallet>(probe, "initial"));
                return wallets;
            }, [probe](walletlifecycle::Update update) {
                if (update.kind == UpdateKind::Ready) probe->ready.release();
            });
        const auto disposed = std::make_shared<std::atomic_bool>(false);
        subscription->whenClosed([disposed] { *disposed = true; });
        const auto cleanup = qScopeGuard([&] {
            subscription->dispose();
            const bool drained = QTest::qWaitFor([&] { return disposed->load(); }, 5'000);
            executor.stopAndJoin();
            QVERIFY(drained);
        });
        QVERIFY(subscription->start());
        QTRY_VERIFY(probe->ready.available() > 0);
        auto pending = subscription->takeInitial();
        QVERIFY(pending);
        QCOMPARE(pending->entries.size(), size_t{1});
        auto& entry = pending->entries.front();
        const auto* original = entry.initial_wallet.get();
        QVERIFY(original);
        QVERIFY(entry.unload_event && entry.unload_event->handler);

        auto rejected = MakeWalletSession(executor, [] {});
        const auto refused = std::make_shared<std::atomic_bool>(false);
        rejected->stop(false, [refused] { *refused = true; });
        QTRY_VERIFY(refused->load());
        QCOMPARE(rejected->start(entry.initial_wallet, entry.unload_event->handler).submitted.rejection,
                 execution::Rejection::Closed);
        QCOMPARE(entry.initial_wallet.get(), original);
        QVERIFY(entry.unload_event->handler);
        QCOMPARE(probe->destroyed.load(), 0);

        auto opening = MakeWalletSession(executor, [] {});
        const auto stopped = std::make_shared<std::atomic_bool>(false);
        const auto stop_opening = qScopeGuard([&] {
            opening->stop(false, [stopped] { *stopped = true; });
            QVERIFY(QTest::qWaitFor([&] { return stopped->load(); }, 5'000));
        });
        {
            const auto started = opening->start(entry.initial_wallet, entry.unload_event->handler);
            QVERIFY(started);
            QCOMPARE(started.borrower.get(), original);
        }
        QVERIFY(!entry.initial_wallet);
        QVERIFY(!entry.unload_event->handler);
        opening->stop(false, [stopped] { stopped->store(true); });
        QTRY_VERIFY(stopped->load());
        QCOMPARE(probe->destroyed.load(), 1);
        QVERIFY(probe->destruction_off_gui);

        pending.reset();
        subscription->dispose();
        QTRY_VERIFY(disposed->load());
        QCOMPARE(probe->destroyed.load(), 1);
    }

    void realObserverLossAndDroppedHandoffStillDrainOwningResources()
    {
        const auto probe = std::make_shared<PhysicalProbe>();
        execution::Executor executor{execution::Executor::Config{}};
        auto observer = std::make_unique<QObject>();
        const QPointer<QObject> guard{observer.get()};
        const auto bridge = std::shared_ptr<QObject>{new QObject, [](QObject* object) {
            if (QThread::currentThread() == object->thread()) delete object;
            else object->deleteLater();
        }};
        auto owner = std::make_shared<walletlifecycle::LoadSubscription>(&executor,
            [probe](walletlifecycle::LoadSubscription::Callback callback) {
                probe->registration_off_gui = QThread::currentThread() != probe->gui;
                callback(std::make_unique<PhysicalWallet>(probe, "inline"));
                return interfaces::MakeCleanupHandler([probe] {
                    probe->disconnect_off_gui = QThread::currentThread() != probe->gui;
                    ++probe->disconnects;
                });
            }, [probe] {
                ++probe->captures;
                std::vector<std::unique_ptr<interfaces::Wallet>> wallets;
                wallets.push_back(std::make_unique<PhysicalWallet>(probe, "initial"));
                return wallets;
            }, [probe, bridge, guard](walletlifecycle::Update update) {
                if (QThread::currentThread() == probe->gui) probe->notification_off_gui = false;
                QMetaObject::invokeMethod(bridge.get(), [probe, guard, update] {
                    (void)update; // Only a value reaches the observer's GUI turn.
                    if (guard) ++probe->gui_publications;
                }, Qt::QueuedConnection);
                if (update.kind == UpdateKind::Ready) probe->ready.release();
                if (update.kind == UpdateKind::Closed) probe->disposed.release();
            });
        QSemaphore drained;
        owner->whenClosed([&] { probe->drained = true; drained.release(); });
        const auto cleanup = qScopeGuard([&] { if (owner) owner->dispose(); drained.acquire(); });
        QVERIFY(owner->start());
        // Withhold GUI dispatch until after destroying its observer.
        QVERIFY(probe->ready.tryAcquire(1, 5000));
        auto pending = owner->takeInitial();
        QVERIFY(pending); QCOMPARE(pending->entries.size(), size_t{1});
        observer.reset(); owner->dispose();
        QVERIFY(!probe->drained.load());
        pending.reset(); owner.reset();
        QTRY_VERIFY(probe->drained.load());
        executor.stopAndJoin();
        QCOMPARE(probe->gui_publications.load(), 0);
        QCOMPARE(probe->disposed.available(), 1);
        QCOMPARE(probe->disconnects.load(), 1);
        QCOMPARE(probe->destroyed.load(), 2);
        QVERIFY(probe->registration_off_gui && probe->metadata_off_gui && probe->disconnect_off_gui && probe->destruction_off_gui && probe->notification_off_gui);
    }
    void capturedQStringContextKeepsOriginalUtf8AndRetiresNatively()
    {
        Fixture f;QVERIFY(f.owner->start());f.drain();
        QString source=QStringLiteral("  ")+QString::fromUtf8("pending-₿-")+QString(40'000,QLatin1Char('x'))+QStringLiteral("  ");const auto native=source.trimmed().toStdString();
        QVERIFY(f.owner->setNotificationContext(source,true,71));source.fill(QLatin1Char('z'));
        f.notify(native);f.notify("independent");QVERIFY(f.owner->setNotificationContext({},false,72));f.drain();
        auto pending=f.owner->takeNotifications();QVERIFY(pending);QCOMPARE(pending->entries.size(),size_t{1});QCOMPARE(pending->entries.front().name,std::string{"independent"});
        QVERIFY(!pending->entries.front().select_wallet);QCOMPARE(pending->entries.front().selection_revision,uint64_t{71});
        pending.reset();f.drain();
        f.owner->dispose();f.drain();QVERIFY(f.quiescent());
    }
    void whitespaceContextDoesNotHideTheUnnamedWallet()
    {
        Fixture f;QVERIFY(f.owner->start());f.drain();QVERIFY(f.owner->setNotificationContext(QStringLiteral("   "),true,83));f.notify("");f.drain();
        auto pending=f.owner->takeNotifications();QVERIFY(pending);QCOMPARE(pending->entries.size(),size_t{1});QVERIFY(pending->entries.front().name.empty());QCOMPARE(pending->entries.front().selection_revision,uint64_t{83});
    }
    void opaqueAdoptionContextKeepsOriginalIdentityAndNativeRetirement()
    {
        Fixture f;
        QVERIFY(f.owner->start());
        f.drain();
        std::optional<Queue> destroyed;
        auto origin = std::shared_ptr<void>(new uint64_t{91}, [&](void* value) {
            destroyed = f.probe->queue_kind;
            delete static_cast<uint64_t*>(value);
        });
        const std::weak_ptr<void> original = origin;
        QVERIFY(f.owner->setNotificationContext({}, false, 1, origin));
        f.notify("original-context");
        QVERIFY(f.owner->setNotificationContext({}, false, 2, {}));
        origin.reset();
        f.drain();
        auto pending = f.owner->takeNotifications();
        QVERIFY(pending);
        QCOMPARE(pending->entries.size(), size_t{1});
        QVERIFY(pending->entries.front().open_origin == original.lock());
        QCOMPARE(pending->entries.front().selection_revision, uint64_t{1});
        QVERIFY(!original.expired());
        pending.reset();
        f.drain();
        QVERIFY(original.expired());
        QVERIFY(destroyed == WorkerKind::Pool || destroyed == WorkerKind::Control);
    }

    void notificationRetainsTheProducingCommandContext()
    {
        Fixture f;
        QVERIFY(f.owner->start()); f.drain();
        f.owner->setNotificationContext("unfinished", true, 41);
        f.notify("unfinished");
        f.notify("unrelated");
        f.owner->setNotificationContext({}, false, 42);
        f.drain();
        auto pending = f.owner->takeNotifications();
        QVERIFY(pending); QCOMPARE(pending->entries.size(), size_t{1});
        QCOMPARE(pending->entries.front().name, std::string{"unrelated"});
        QVERIFY(!pending->entries.front().select_wallet);
        QCOMPARE(pending->entries.front().selection_revision, uint64_t{41});
        QCOMPARE(f.probe->destroyed.size(), size_t{1});
        QCOMPARE(f.probe->destroyed.front().first, std::string{"unfinished"});
        QCOMPARE(f.probe->destroyed.front().second, std::optional<Queue>{WorkerKind::Pool});
        pending.reset(); f.drain();
        f.notify("after-command"); f.drain();
        pending = f.owner->takeNotifications();
        QVERIFY(pending); QCOMPARE(pending->entries.size(), size_t{1});
        QVERIFY(pending->entries.front().select_wallet);
        QCOMPARE(pending->entries.front().selection_revision, uint64_t{42});
    }
    void legalRetirementSchedules_data()
    {
        QTest::addColumn<int>("stage");
        QTest::addColumn<bool>("inline_callback");
        for (int stage{0}; stage < 8; ++stage) {
            for (const bool callback : {false, true}) {
                const QByteArray tag = QByteArray{"retire-"} + QByteArray::number(stage) + (callback ? "-inline" : "-snapshot");
                QTest::newRow(tag.constData()) << stage << callback;
            }
        }
    }
    void legalRetirementSchedules()
    {
        QFETCH(int, stage);
        QFETCH(bool, inline_callback);
        Fixture f; f.wallet_list = {"DO_NOT_TRACE_private_wallet"};
        const auto record_trace = qScopeGuard([&] {
            QJsonArray trace;
            for (const auto& event : f.trace) trace.append(QString::fromStdString(event));
            qInfo().noquote() << QJsonDocument{QJsonObject{{"stage", stage}, {"inline_callback", inline_callback}, {"events", trace}}}.toJson(QJsonDocument::Compact);
        });
        if (inline_callback) f.during_registration = [&] { f.callback(f.wallet("DO_NOT_TRACE_callback")); };
        QVERIFY(f.owner->start());
        if (stage >= 1) QVERIFY(f.step(WorkerKind::Pool));
        if (stage >= 2) QVERIFY(f.step(WorkerKind::Control));
        std::unique_ptr<walletlifecycle::LoadSubscription::PendingLoad> pending;
        if (stage >= 3) { pending = f.owner->takeInitial(); QVERIFY(pending); }
        if (stage >= 4) pending.reset();
        if (stage >= 5) QVERIFY(f.step(WorkerKind::Control));
        if (stage >= 6) f.notify("DO_NOT_TRACE_after_initial_disposal");
        if (stage >= 7) f.drain();
        f.owner->dispose();
        if (pending) {
            // Worker turns cannot retire the handler while the original
            // handoff still holds the wallet.
            while (f.step(WorkerKind::Control)) {}
            QVERIFY(f.probe->disconnects.empty());
            QVERIFY(f.probe->destroyed.empty());
            pending.reset();
        }
        f.drain();
        QCOMPARE(f.count(UpdateKind::Closed), 1);
        QCOMPARE(f.probe->disconnects.size(), f.probe->registrations.size());
        QCOMPARE(f.count(UpdateKind::Ready), stage >= 2 ? 1 : 0);
        if (f.callback) f.notify("DO_NOT_TRACE_late");
        f.drain();
        QVERIFY(f.quiescent());
        for (const auto& event : f.trace) QVERIFY(event.find("DO_NOT_TRACE") == std::string::npos);
        for (const auto& entry : f.probe->destroyed) QVERIFY(entry.second == WorkerKind::Pool || entry.second == WorkerKind::Control);
    }
    void callbackDuringRegistrationRetainsBothInitialAndNotifiedWallets()
    {
        Fixture f;
        f.wallet_list = {"initial"};
        f.during_registration = [&] { f.callback(f.wallet("inline")); };
        QVERIFY(f.owner->start());
        QVERIFY(!f.owner->takeInitial());
        QVERIFY(f.step(WorkerKind::Pool));
        QCOMPARE(f.probe->registrations, std::vector<std::optional<Queue>>{WorkerKind::Pool});
        QCOMPARE(f.probe->captures, std::vector<std::optional<Queue>>{WorkerKind::Pool});
        QVERIFY(f.publications.empty());
        f.drain();
        QCOMPARE(f.count(UpdateKind::Ready), 1);
        auto initial = f.owner->takeInitial();
        QVERIFY(initial); QCOMPARE(initial->entries.size(), size_t{1});
        QCOMPARE(initial->entries.front().name, std::string{"initial"});
        QVERIFY(!f.owner->takeNotifications());
        initial.reset(); f.drain();
        auto changed = f.owner->takeNotifications();
        QVERIFY(changed); QCOMPARE(changed->entries.size(), size_t{1});
        QCOMPARE(changed->entries.front().name, std::string{"inline"});
        changed.reset(); f.drain();
        f.owner->dispose(); f.drain();
        QCOMPARE(f.count(UpdateKind::Closed), 1);
        QCOMPARE(f.probe->destroyed.size(), size_t{2});
        for (const auto& entry : f.probe->names) QCOMPARE(entry.second, std::optional<Queue>{WorkerKind::Pool});
        for (const auto& entry : f.probe->destroyed) QCOMPARE(entry.second, std::optional<Queue>{WorkerKind::Control});
        QCOMPARE(f.probe->disconnects, std::vector<std::optional<Queue>>{WorkerKind::Control});
        QVERIFY(f.quiescent());
    }
    void retirementBeforeRegistrationOutcomeCannotPublishReady()
    {
        Fixture f; f.wallet_list = {"retired"};
        QVERIFY(f.owner->start());
        QVERIFY(f.step(WorkerKind::Pool));
        f.owner->dispose();
        QVERIFY(f.probe->disconnects.empty());
        QVERIFY(f.step(WorkerKind::Control));
        f.drain();
        QCOMPARE(f.count(UpdateKind::Ready), 0);
        QCOMPARE(f.count(UpdateKind::Closed), 1);
        QVERIFY(!f.owner->takeInitial());
        QCOMPARE(f.probe->destroyed.size(), size_t{1});
        QCOMPARE(f.probe->destroyed.front().second, std::optional<Queue>{WorkerKind::Control});
        QVERIFY(f.quiescent());
    }
    void executorClosePreservesHandoffAndSubscriptionRetirement()
    {
        Fixture f;
        f.wallet_list = {"original"};
        QVERIFY(f.owner->setNotificationContext(QStringLiteral("original"), false));
        QVERIFY(f.owner->start());
        f.drain();
        auto pending = f.owner->takeInitial();
        QVERIFY(pending);
        QCOMPARE(pending->entries.size(), size_t{1});
        f.executor.stopAndJoin();
        f.owner->dispose();
        pending.reset();
        QVERIFY(f.probe->destroyed.empty());
        f.drain();
        QCOMPARE(f.probe->destroyed.size(), size_t{1});
        QCOMPARE(f.probe->destroyed.front().second, std::optional<Queue>{WorkerKind::Control});
        QCOMPARE(f.probe->destroyed_before_disconnect, std::vector<size_t>{1});
        QCOMPARE(f.count(UpdateKind::Closed), 1);
    }

    void droppedGuiHandoffRetiresShadowsBeforeParentCleanup()
    {
        Fixture f; f.wallet_list = {"one", "two"};
        QVERIFY(f.owner->start()); f.drain();
        auto pending = f.owner->takeInitial();
        QVERIFY(pending); QCOMPARE(pending->entries.size(), size_t{2});
        f.owner->dispose();
        QVERIFY(!f.step(WorkerKind::Control));
        pending.reset();
        QVERIFY(f.probe->destroyed.empty());
        QVERIFY(f.step(WorkerKind::Control));
        QCOMPARE(f.probe->destroyed.size(), size_t{2});
        QCOMPARE(f.probe->unload_disconnects, std::vector<std::optional<Queue>>(2, WorkerKind::Control));
        f.drain();
        QCOMPARE(f.probe->destroyed_before_disconnect, std::vector<size_t>{2});
        QCOMPARE(f.probe->disconnects.size(), size_t{1});
        QCOMPARE(f.count(UpdateKind::InitialLoad), 0);
        QCOMPARE(f.count(UpdateKind::Closed), 1);
        QVERIFY(f.quiescent());
    }
    void initialPresentationIsBoundedAndHasAnOwnedContinuation()
    {
        Fixture f;
        for (int i{0}; i < 35; ++i) f.wallet_list.push_back("wallet-" + util::ToString(i));
        QVERIFY(f.owner->start()); f.drain();
        size_t presented{0}; int batches{0};
        for (;;) {
            auto pending = f.owner->takeInitial();
            QVERIFY(pending);
            if (pending->entries.empty()) break;
            QVERIFY(pending->entries.size() <= 16);
            presented += pending->entries.size(); ++batches;
            QVERIFY(!f.owner->takeInitial());
            const auto before = f.count(UpdateKind::InitialLoad);
            pending.reset(); f.drain();
            QCOMPARE(f.count(UpdateKind::InitialLoad), before + 1);
        }
        QCOMPARE(presented, size_t{35}); QCOMPARE(batches, 3);
        QCOMPARE(f.probe->destroyed.size(), size_t{35});
    }
    void absentProducerIsAnExplicitFailureBeforeSnapshotCapture()
    {
        Fixture f; f.registration_missing = true;
        QVERIFY(f.owner->start()); f.drain();
        QCOMPARE(f.count(UpdateKind::Ready), 0);
        QCOMPARE(f.count(UpdateKind::Failed), 1);
        QCOMPARE(f.count(UpdateKind::Closed), 1);
        QVERIFY(f.probe->captures.empty()); QVERIFY(f.probe->disconnects.empty());
        QVERIFY(f.quiescent());
    }
    void captureFailureOwnsOneTerminalFailureAndDisconnect()
    {
        Fixture f; f.capture_failure = true;
        QVERIFY(f.owner->start()); f.drain();
        QCOMPARE(f.count(UpdateKind::Ready), 0);
        QCOMPARE(f.count(UpdateKind::Failed), 1);
        QCOMPARE(f.count(UpdateKind::Closed), 1);
        QCOMPARE(f.probe->disconnects.size(), size_t{1});
        f.notify("late"); f.drain();
        QCOMPARE(f.count(UpdateKind::Changed), 0);
        QCOMPARE(f.probe->destroyed.back().second, std::optional<Queue>{WorkerKind::Pool});
        QVERIFY(f.quiescent());
    }
    void blockedLoadSubscriptionCleanupDoesNotBlockControl()
    {
        struct Gate {
            std::mutex mutex;
            std::condition_variable cv;
            bool entered{false};
            bool released{false};
            std::thread::id thread_id{};
            void enterAndWait()
            {
                std::unique_lock lock{mutex};
                entered = true;
                thread_id = std::this_thread::get_id();
                cv.notify_all();
                cv.wait(lock, [this] { return released; });
            }
            void release()
            {
                std::lock_guard lock{mutex};
                released = true;
                cv.notify_all();
            }
            bool waitEntered()
            {
                std::unique_lock lock{mutex};
                return cv.wait_for(lock, std::chrono::seconds{5}, [this] { return entered; });
            }
            std::thread::id threadId()
            {
                std::lock_guard lock{mutex};
                return thread_id;
            }
        };

        execution::Executor executor{execution::Executor::Config{}};
        const auto gate = std::make_shared<Gate>();
        const auto unblock = qScopeGuard([gate] { gate->release(); });
        std::atomic_bool ready{false};
        std::atomic_bool closed{false};
        auto subscription = std::make_shared<walletlifecycle::LoadSubscription>(
            &executor,
            [gate](walletlifecycle::LoadSubscription::Callback) {
                return interfaces::MakeCleanupHandler([gate] { gate->enterAndWait(); });
            },
            [] { return std::vector<std::unique_ptr<interfaces::Wallet>>{}; },
            [&](walletlifecycle::Update update) {
                if (update.kind == UpdateKind::Ready) ready.store(true);
            });
        QVERIFY(subscription->start());
        QTRY_VERIFY(ready.load());

        subscription->dispose();
        subscription->whenClosed([&] { closed.store(true); });
        QVERIFY(gate->waitEntered());
        QVERIFY(!closed.load());

        // Control must stay responsive while LoadSubscription::cleanup() is
        // blocked disconnecting the load handler on WorkerKind::Pool.
        auto control = executor.makeQueue(WorkerKind::Control);
        std::atomic_bool control_ran{false};
        std::mutex tid_mutex;
        std::thread::id control_tid{};
        QVERIFY(control.post([&] {
            {
                std::lock_guard lock{tid_mutex};
                control_tid = std::this_thread::get_id();
            }
            control_ran.store(true);
        }));
        QTRY_VERIFY(control_ran.load());
        {
            std::lock_guard lock{tid_mutex};
            QVERIFY(gate->threadId() != control_tid);
        }

        gate->release();
        QTRY_VERIFY(closed.load());
        subscription.reset();
        executor.stopAndJoin();
    }
};

BITCOINQML_REGISTER_QT_TEST(WalletLifecycleTests)
#include <test_walletlifecycle.moc>
