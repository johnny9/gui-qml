// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/executor.h>
#include <qml/models/peercommandmodel.h>
#include <qml/models/peerlistmodel.h>
#include <qml/models/peerselectionmodel.h>
#include <test/mocks/manualexecutor.h>
#include <test/mocks/mocknode.h>
#include <test/qt_test_registry.h>
#include <netbase.h>

#include <QScopeGuard>
#include <QSemaphore>
#include <QThread>
#include <QtTest/QtTest>

#include <atomic>
#include <deque>
#include <stdexcept>

namespace {
CNodeStats Peer(NodeId id, const std::string& address)
{
    CNodeStats value{};
    value.nodeid = id;
    value.addr = CAddress{LookupNumeric(address), NODE_NONE};
    value.m_addr_name = address;
    value.m_connected = NodeClock::time_point{std::chrono::seconds{1000}};
    value.m_session_id = "original-session";
    value.cleanSubVer = "/original/";
    value.m_conn_type = ConnectionType::MANUAL;
    value.m_network = NET_IPV4;
    return value;
}

struct Fixture {
    ManualExecutor execution;
    std::shared_ptr<execution::WorkerQueue> node_queue{
        std::make_shared<execution::WorkerQueue>(execution.executor().makeQueue(execution::WorkerKind::Node))};
    std::deque<std::function<void()>> gui;
    interfaces::Node::NodesStats peers;
    banmap_t bans;
    MockNode node;
    bool ready{true}, inventory_available{true};
    int disconnects{0}, ban_writes{0}, address_disconnects{0};
    std::vector<NodeId> disconnected_ids;
    std::unique_ptr<PeerCommandModel> commands;
    std::unique_ptr<PeerListModel> source;
    std::unique_ptr<PeerListProxyModel> proxy;

    Fixture()
    {
        peers.emplace_back(Peer(7, "10.0.0.7:8333"), true, CNodeStateStats{});
        peers.emplace_back(Peer(8, "10.0.0.8:8333"), true, CNodeStateStats{});
        node.get_nodes_stats_fn = [&](auto& out) { out = peers; return inventory_available; };
        node.get_banned_fn = [&](auto& out) { out = bans; return true; };
        node.disconnect_by_id_fn = [&](NodeId id) { ++disconnects; disconnected_ids.push_back(id); return true; };
        node.ban_fn = [&](const CNetAddr&, int64_t) { ++ban_writes; return true; };
        node.disconnect_by_address_fn = [&](const CNetAddr&) { ++address_disconnects; return true; };
        const guithread::Post post = [&](auto turn) { gui.push_back(std::move(turn)); };
        commands = std::make_unique<PeerCommandModel>(node, node_queue, post, [&] { return ready; });
        source = std::make_unique<PeerListModel>(node, nullptr, true, post,
            [] { return NodeClock::now(); }, node_queue);
        source->setCommands(commands.get());
        proxy = std::make_unique<PeerListProxyModel>(nullptr);
        proxy->setSourceModel(source.get());
    }

    bool publish()
    {
        if (gui.empty()) return false;
        auto turn = std::move(gui.front());
        gui.pop_front();
        turn();
        return true;
    }

    bool settle()
    {
        for (int turn = 0; turn < 40; ++turn) {
            execution.drain();
            while (publish()) {}
            if (execution.quiescent() && gui.empty()) return true;
        }
        return false;
    }

    PeerDetailsModel* details(NodeId id) { return proxy->peerDetailsAt(proxy->indexOfNodeId(id)); }
    ~Fixture() { stop(); }

    void stop()
    {
        if (commands) commands->close();
        if (proxy) proxy->close();
        if (source) source->close();
        proxy.reset();
        source.reset();
        commands.reset();
        settle();
    }
};
} // namespace

class PeerCommandTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase() { qRegisterMetaType<PeerCommandModel::Outcome>(); }

    void commandIsIndependentOfSelectionAndSingleFlight()
    {
        Fixture f;
        QVERIFY(f.settle());
        auto* first = f.details(7);
        auto* second = f.details(8);
        QVERIFY(first && second);
        PeerSelectionModel selection;
        selection.setSource(f.proxy.get());
        QVERIFY(selection.select(first));

        QObject owner;
        QSignalSpy finished{f.commands.get(), &PeerCommandModel::finished};
        QVERIFY(f.commands->requestDisconnect(first, &owner));
        QCOMPARE(f.commands->prompt(), PeerCommandModel::Prompt::Disconnect);
        QCOMPARE(f.commands->promptOwner(), &owner);
        QCOMPARE(f.commands->targetAddress(), first->address());
        // Another request while prompt is open is refused.
        QVERIFY(!f.commands->requestDisconnect(second, &owner));

        QVERIFY(f.commands->confirm(&owner));
        QCOMPARE(f.commands->prompt(), PeerCommandModel::Prompt::None);
        QVERIFY(f.commands->pending());
        // Selection change does not retarget the confirmed command.
        QVERIFY(selection.select(second));
        QCOMPARE(selection.selectedDetails(), second);
        QCOMPARE(f.disconnects, 0);

        QVERIFY(f.execution.step(execution::WorkerKind::Node));
        QCOMPARE(f.disconnected_ids, std::vector<NodeId>{7});
        QVERIFY(f.commands->pending());
        // Cannot start another command while in flight.
        QVERIFY(!f.commands->requestDisconnect(second, &owner));

        QVERIFY(f.settle());
        QVERIFY(!f.commands->pending());
        QCOMPARE(finished.size(), 1);
        QCOMPARE(f.commands->lastOutcome(), PeerCommandModel::Outcome::Succeeded);
        QVERIFY(!f.commands->errorShown());
        QCOMPARE(selection.selectedDetails(), second);
        QVERIFY(!f.commands->confirm(&owner));
        QCOMPARE(f.disconnects, 1);
    }

    void backendChecksOriginalConnectionBeforeMutation_data()
    {
        QTest::addColumn<int>("change");
        QTest::newRow("reused-id-new-time") << 0;
        QTest::newRow("reused-id-new-address") << 1;
        QTest::newRow("reused-id-new-port") << 2;
        QTest::newRow("reused-id-new-session") << 3;
        QTest::newRow("missing-original") << 4;
        QTest::newRow("read-unavailable") << 5;
    }

    void backendChecksOriginalConnectionBeforeMutation()
    {
        QFETCH(int, change);
        Fixture f;
        QVERIFY(f.settle());
        auto* original = f.details(7);
        QVERIFY(original);

        QObject owner;
        QVERIFY(f.commands->requestDisconnect(original, &owner));
        QVERIFY(f.commands->confirm(&owner));
        auto& replacement = std::get<0>(f.peers.front());
        if (change == 0) replacement.m_connected += std::chrono::seconds{1};
        else if (change == 1) replacement.addr = CAddress{LookupNumeric("10.0.0.9:8333"), NODE_NONE};
        else if (change == 2) replacement.addr = CAddress{LookupNumeric("10.0.0.7:18444"), NODE_NONE};
        else if (change == 3) replacement.m_session_id = "replacement-session";
        else if (change == 4) f.peers.erase(f.peers.begin());
        else f.inventory_available = false;

        QVERIFY(f.settle());
        QCOMPARE(f.disconnects, 0);
        QCOMPARE(f.ban_writes, 0);
        QCOMPARE(f.commands->lastOutcome(), PeerCommandModel::Outcome::Rejected);
        QVERIFY(f.commands->errorShown());
        QCOMPARE(f.commands->errorOwner(), &owner);
        QVERIFY(!f.commands->errorText().isEmpty());
    }

    void banOutcomesAndPartialFailure_data()
    {
        QTest::addColumn<int>("fault");
        QTest::newRow("successful-both") << 0;
        QTest::newRow("ban-refused") << 1;
        QTest::newRow("disconnect-not-confirmed") << 2;
        QTest::newRow("disconnect-throws-after-ban") << 3;
        QTest::newRow("ban-throws") << 4;
    }

    void banOutcomesAndPartialFailure()
    {
        QFETCH(int, fault);
        Fixture f;
        QVERIFY(f.settle());
        auto* original = f.details(7);
        QVERIFY(original);
        QString banned, disconnected;
        int64_t duration{0};
        f.node.ban_fn = [&](const CNetAddr& address, int64_t seconds) {
            ++f.ban_writes;
            banned = QString::fromStdString(address.ToStringAddr());
            duration = seconds;
            if (fault == 1) return false;
            if (fault == 4) throw std::runtime_error("ban failed");
            return true;
        };
        f.node.disconnect_by_address_fn = [&](const CNetAddr& address) {
            ++f.address_disconnects;
            disconnected = QString::fromStdString(address.ToStringAddr());
            if (fault == 3) throw std::runtime_error("disconnect failed");
            return fault != 2;
        };

        QVERIFY(f.commands->requestBan(original, int(PeerCommandModel::BanDuration::Day)));
        QCOMPARE(f.commands->banDurationText(), QStringLiteral("1 day"));
        QVERIFY(f.commands->confirm());
        QVERIFY(f.settle());
        QCOMPARE(f.ban_writes, 1);
        QCOMPARE(banned, QStringLiteral("10.0.0.7"));
        QCOMPARE(duration, int64_t{86400});
        QCOMPARE(f.address_disconnects, fault == 1 || fault == 4 ? 0 : 1);
        if (f.address_disconnects) QCOMPARE(disconnected, banned);

        const auto expected = fault == 0 ? PeerCommandModel::Outcome::Succeeded
            : (fault == 2 || fault == 3) ? PeerCommandModel::Outcome::PartiallyApplied
                                         : PeerCommandModel::Outcome::Rejected;
        QCOMPARE(f.commands->lastOutcome(), expected);
        QCOMPARE(f.commands->errorShown(), fault != 0);
    }

    void confirmationCancelOwnerGuardAndInvalidDuration()
    {
        Fixture f;
        QVERIFY(f.settle());
        auto* detail = f.details(7);
        QVERIFY(detail);
        QObject left, right;

        QVERIFY(f.commands->requestDisconnect(detail, &left));
        // Wrong owner cannot cancel or confirm another view's prompt.
        QVERIFY(!f.commands->cancel(&right));
        QVERIFY(!f.commands->confirm(&right));
        QCOMPARE(f.commands->prompt(), PeerCommandModel::Prompt::Disconnect);

        QVERIFY(f.commands->cancel(&left));
        QCOMPARE(f.commands->prompt(), PeerCommandModel::Prompt::None);
        QCOMPARE(f.commands->lastOutcome(), PeerCommandModel::Outcome::Cancelled);
        QCOMPARE(f.disconnects, 0);

        // Unsupported duration is rejected before hitting Core ban().
        QVERIFY(f.commands->requestBan(detail, 3601, &left));
        QVERIFY(f.commands->confirm(&left));
        QVERIFY(f.settle());
        QCOMPARE(f.ban_writes, 0);
        QCOMPARE(f.commands->lastOutcome(), PeerCommandModel::Outcome::Rejected);
        QVERIFY(f.commands->errorShown());
        f.commands->dismissError(&right);
        QVERIFY(f.commands->errorShown());
        f.commands->dismissError(&left);
        QVERIFY(!f.commands->errorShown());
    }

    void closePreventsNewCommandsAndCommittedWorkCompletes()
    {
        Fixture f;
        QVERIFY(f.settle());
        auto* detail = f.details(7);
        QVERIFY(detail);

        QSignalSpy finished{f.commands.get(), &PeerCommandModel::finished};
        QVERIFY(f.commands->requestDisconnect(detail));
        QVERIFY(f.commands->confirm());
        f.commands->close();
        QVERIFY(!f.commands->canStart());
        QVERIFY(!f.commands->requestDisconnect(detail));

        QVERIFY(f.settle());
        // tryRun() is committed: accepted Core effect runs to completion, but no late GUI signals fire after close().
        QCOMPARE(f.disconnects, 1);
        QCOMPARE(finished.size(), 0);
    }

    void independentSelectionsAndReentrantFallbackKeepTheirExactFacades()
    {
        Fixture f;
        f.peers.emplace_back(Peer(9, "10.0.0.9:8333"), true, CNodeStateStats{});
        QVERIFY(f.settle());
        auto* first = f.details(7);
        auto* second = f.details(8);
        auto* third = f.details(9);
        QVERIFY(first && second && third);
        PeerSelectionModel left, right;
        left.setSource(f.proxy.get());
        right.setSource(f.proxy.get());
        QVERIFY(left.select(first));
        QVERIFY(right.select(second));
        QCOMPARE(left.selectedDetails(), first);
        QCOMPARE(right.selectedDetails(), second);
        left.setAutoSelectFirst(true);
        bool chose_third{false};
        connect(&left, &PeerSelectionModel::changed, &left, [&] {
            if (!chose_third && left.phase() == PeerSelectionModel::Phase::NoSelection) {
                chose_third = true;
                QVERIFY(left.select(third));
            }
        });
        f.peers.erase(f.peers.begin());
        f.source->refresh();
        QVERIFY(f.settle());
        QVERIFY(chose_third);
        QCOMPARE(left.selectedDetails(), third);
        QCOMPARE(right.selectedDetails(), second);
        left.clear();
        QCOMPARE(left.phase(), PeerSelectionModel::Phase::NoSelection);
        QCOMPARE(right.selectedDetails(), second);
        f.proxy->close();
        QCOMPARE(right.phase(), PeerSelectionModel::Phase::Stopped);
        QVERIFY(!right.select(second));
    }

    void sessionHandshakePromotionAndDelayedConstructorKeepConnectionOwnership()
    {
        Fixture f;
        std::get<0>(f.peers.front()).m_session_id.clear();
        QVERIFY(f.settle());
        auto* original = f.details(7);
        QVERIFY(original);
        const QPointer<PeerDetailsModel> old{original};
        const auto identity = original->connectionId();
        auto held = f.source->data(f.source->index(f.source->rowForId(7)), PeerListModel::StatsRole).value<PeerStatsHandle>();
        QSignalSpy disconnected{original, &PeerDetailsModel::disconnected};
        std::get<0>(f.peers.front()).m_session_id = "established-session";
        f.source->refresh();
        QVERIFY(f.settle());
        QCOMPARE(disconnected.size(), 0);
        QVERIFY(original->connected());
        QCOMPARE(original->connectionId(), identity);
        QCOMPARE(original->sessionId(), QStringLiteral("established-session"));
        std::get<0>(f.peers.front()).m_connected += std::chrono::seconds{1};
        f.source->refresh();
        QVERIFY(f.execution.step(execution::WorkerKind::Node));
        QVERIFY(f.publish());
        QCOMPARE(disconnected.size(), 1);
        PeerDetailsModel delayed{held, f.source.get()};
        QVERIFY(!delayed.connected());
        QVERIFY(!delayed.canDisconnect());
        auto* replacement = f.details(7);
        QVERIFY(replacement && replacement->connected());
        QVERIFY(replacement->connectionId() != identity);
        QVERIFY(!old || !old->connected());
    }

    void realThreadWriteKeepsGuiResponsive()
    {
        MockNode node;
        execution::Executor executor{execution::Executor::Config{}};
        const auto core = std::make_shared<execution::WorkerQueue>(executor.makeQueue(execution::WorkerKind::Node));
        std::atomic<bool> off_gui{true};
        std::atomic<int> mutations{0};
        QSemaphore entered, release;
        bool heartbeat{false};
        const auto peer = Peer(7, "10.0.0.7:8333");
        std::unique_ptr<PeerCommandModel> commands;
        std::unique_ptr<PeerListModel> source;
        std::unique_ptr<PeerDetailsModel> detail;
        const auto finish = qScopeGuard([&] {
            release.release();
            detail.reset();
            if (source) source->close();
            source.reset();
            if (commands) commands->close();
            commands.reset();
            const auto drained = std::make_shared<std::atomic_bool>(false);
            core->close();
            core->whenDrained([drained] { *drained = true; });
            const bool disposed = QTest::qWaitFor([&] { return drained->load(); }, 5000);
            executor.stopAndJoin();
            QVERIFY2(disposed, "Native work must drain before fixture destruction");
        });
        node.get_nodes_stats_fn = [&](auto& result) {
            if (QThread::currentThread() == qApp->thread()) off_gui = false;
            result = {{peer, true, CNodeStateStats{}}};
            return true;
        };
        node.disconnect_by_id_fn = [&](NodeId id) {
            if (QThread::currentThread() == qApp->thread()) off_gui = false;
            if (id != 7) return false;
            entered.release();
            release.acquire();
            ++mutations;
            return true;
        };
        commands = std::make_unique<PeerCommandModel>(node, core, guithread::Post{}, [] { return true; });
        source = std::make_unique<PeerListModel>(node, nullptr, true, guithread::Post{}, [] { return NodeClock::now(); }, core);
        source->setCommands(commands.get());
        QTRY_COMPARE(source->rowCount(), 1);
        detail = std::make_unique<PeerDetailsModel>(source->data(source->index(0), PeerListModel::StatsRole).value<PeerStatsHandle>(), source.get());
        QVERIFY(commands->requestDisconnect(detail.get()));
        QVERIFY(commands->confirm());
        const bool running = entered.tryAcquire(1, 5000);
        if (!running) release.release();
        QVERIFY(running);
        QMetaObject::invokeMethod(qApp, [&] { heartbeat = true; }, Qt::QueuedConnection);
        QTRY_VERIFY(heartbeat);
        QVERIFY(commands->pending());
        QCOMPARE(mutations.load(), 0);
        release.release();
        QTRY_VERIFY(!commands->pending());
        QCOMPARE(commands->lastOutcome(), PeerCommandModel::Outcome::Succeeded);
        QCOMPARE(mutations.load(), 1);
        QVERIFY(off_gui.load());
    }

    void reentrantSuccessorInFinishedHandlerStartsCleanly()
    {
        Fixture f;
        QVERIFY(f.settle());
        auto* first = f.details(7);
        auto* second = f.details(8);
        QVERIFY(first && second);
        bool successor_started{false};
        QSignalSpy finished{f.commands.get(), &PeerCommandModel::finished};
        connect(f.commands.get(), &PeerCommandModel::finished, this, [&] {
            if (successor_started) return;
            successor_started = true;
            QVERIFY(f.commands->requestDisconnect(second));
            QVERIFY(f.commands->confirm());
        });
        QVERIFY(f.commands->requestDisconnect(first));
        QVERIFY(f.commands->confirm());
        QVERIFY(f.settle());
        QVERIFY(successor_started);
        QCOMPARE(f.disconnected_ids, (std::vector<NodeId>{7, 8}));
        QCOMPARE(finished.size(), 2);
    }

    void retainedDetailsAndCopiedPresentationDoNotHoldNativeDrain()
    {
        Fixture f;
        QVERIFY(f.settle());
        auto& raw = std::get<0>(f.peers.front());
        raw.m_addr_name.assign(4096, 'a');
        raw.addrLocal.assign(4096, 'b');
        raw.cleanSubVer.assign(4096, 'c');
        f.source->refresh();
        QVERIFY(f.settle());
        auto* detail = f.details(7);
        QVERIFY(detail);
        const auto address = detail->address(), local = detail->addressLocal(), agent = detail->userAgent();
        QCOMPARE(address, QString(512, QLatin1Char{'a'}));
        QCOMPARE(local, QString(512, QLatin1Char{'b'}));
        QCOMPARE(agent, QString(512, QLatin1Char{'c'}));
        auto loan = f.source->data(f.source->index(f.source->rowForId(7)), PeerListModel::StatsRole).value<PeerStatsHandle>();
        const std::weak_ptr<const CNodeCombinedStats> native{loan};
        loan.reset();
        const auto reads = f.node.calls.getNodesStats.load();
        f.commands->close();
        f.proxy->close();
        f.source->close();
        f.execution.drain();
        QVERIFY(f.execution.quiescent());
        QVERIFY(native.expired());
        QCOMPARE(detail->address(), address);
        QCOMPARE(detail->addressLocal(), local);
        QCOMPARE(detail->userAgent(), agent);
        QCOMPARE(detail->nodeIdText(), QStringLiteral("7"));
        QVERIFY(!detail->connected());
        QVERIFY(!f.commands->requestDisconnect(detail));
        QVERIFY(!f.commands->requestBan(detail, int(PeerCommandModel::BanDuration::Day)));
        QCOMPARE(f.node.calls.getNodesStats.load(), reads);
        QCOMPARE(f.disconnects, 0);
        QCOMPARE(f.ban_writes, 0);
    }
};

BITCOINQML_REGISTER_QT_TEST(PeerCommandTests)
#include <test_peercommands.moc>
