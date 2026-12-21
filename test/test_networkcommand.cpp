// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/nodemodel.h>
#include <qml/executor.h>
#include <qml/uiservices.h>
#include <test/mocks/manualexecutor.h>
#include <test/mocks/mocknode.h>
#include <util/translation.h>
#include <test/qt_test_registry.h>

#include <QCoreApplication>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QThread>
#include <QtTest/QtTest>

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {
struct NoopHandler final : interfaces::Handler {
    void disconnect() override {}
};

void ConfigureDefaults(MockNode& node)
{
    node.handle_notify_block_tip_fn = [](auto) { return std::make_unique<NoopHandler>(); };
    node.handle_notify_header_tip_fn = [](auto) { return std::make_unique<NoopHandler>(); };
    node.handle_notify_num_connections_changed_fn = [](auto) { return std::make_unique<NoopHandler>(); };
    node.handle_notify_network_active_changed_fn = [](auto) { return std::make_unique<NoopHandler>(); };
    node.handle_notify_alert_changed_fn = [](auto) { return std::make_unique<NoopHandler>(); };
    node.handle_message_box_fn = [](auto) { return std::make_unique<NoopHandler>(); };
    node.handle_question_fn = [](auto) { return std::make_unique<NoopHandler>(); };
    node.handle_banned_list_changed_fn = [](auto) { return std::make_unique<NoopHandler>(); };
    node.get_warnings_fn = [] { return Untranslated(""); };
    node.get_num_blocks_fn = [] { return 10; };
    node.is_initial_block_download_fn = [] { return false; };
    node.get_node_count_fn = [](ConnectionDirection) { return size_t{0}; };
}

struct NetworkNode final : MockNode {
    std::function<void(bool)> set_active;
    void setNetworkActive(bool value) override { if (set_active) set_active(value); }
};

struct ManualFixture {
    ManualExecutor worker;
    std::shared_ptr<execution::WorkerQueue> priority{std::make_shared<execution::WorkerQueue>(worker.executor().makeQueue(execution::WorkerKind::Priority))};
    std::shared_ptr<execution::WorkerQueue> utility{std::make_shared<execution::WorkerQueue>(worker.executor().makeQueue(execution::WorkerKind::Pool))};
    UiServices ui_services{{{}, utility, utility}};
    std::deque<std::function<void()>> gui;
    NetworkNode node;
    interfaces::Node::NotifyNetworkActiveChangedFn network_changed;
    bool active{true};
    bool throw_write{false};
    bool ignore_write{false};
    std::vector<bool> writes;
    std::unique_ptr<NodeModel> model;

    explicit ManualFixture(bool backend_ready = true)
    {
        ConfigureDefaults(node);
        node.get_network_active_fn = [this] { return active; };
        node.handle_notify_network_active_changed_fn = [this](auto cb) {
            network_changed = std::move(cb);
            return std::make_unique<NoopHandler>();
        };
        node.set_active = [this](bool value) {
            writes.push_back(value);
            if (std::exchange(throw_write, false)) throw std::runtime_error{"setNetworkActive failed"};
            if (ignore_write) return;
            if (active != value) {
                active = value;
                if (network_changed) network_changed(value);
            }
        };
        NodeModel::Services services;
        services.post = [this](auto turn) { gui.push_back(std::move(turn)); };
        services.status_executor = &worker.executor();
        services.diagnostics = &ui_services;
        model = std::make_unique<NodeModel>(node, backend_ready, std::move(services));
    }

    ~ManualFixture()
    {
        if (model) model->beginShutdown();
        model.reset();
        settle();
    }

    void publish()
    {
        while (!gui.empty()) {
            auto turn = std::move(gui.front());
            gui.pop_front();
            turn();
        }
    }

    void settle()
    {
        for (int pass = 0; pass < 16; ++pass) {
            worker.drain();
            publish();
        }
    }
};
} // namespace

class NetworkCommandTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void refusesToggleUntilStatusObserved()
    {
        ManualFixture f(/*backend_ready=*/false);
        f.settle();
        QVERIFY(!f.model->networkActionReady());
        f.model->setPause(true);
        QVERIFY(!f.model->networkActionPending());
        QVERIFY(!f.model->networkActionError().isEmpty());
        QVERIFY(f.writes.empty());
    }

    void toggleRunsOnNodeQueueAndUpdatesPauseState()
    {
        ManualFixture f;
        f.settle();
        QVERIFY(f.model->networkActionReady());
        QVERIFY(!f.model->pause());

        QSignalSpy pause_spy{f.model.get(), &NodeModel::pauseChanged};
        QSignalSpy pending_spy{f.model.get(), &NodeModel::networkActionPendingChanged};
        f.model->setPause(true);
        QVERIFY(f.model->networkActionPending());
        QVERIFY(f.writes.empty());

        f.settle();
        QCOMPARE(f.writes, std::vector<bool>{false});
        QVERIFY(f.model->pause());
        QVERIFY(!f.model->networkActionPending());
        QVERIFY(f.model->networkActionError().isEmpty());
        QCOMPARE(pause_spy.size(), 1);
        QCOMPARE(pending_spy.size(), 2);
    }

    void rapidTogglesCoalesceToLatestIntent()
    {
        ManualFixture f;
        f.settle();
        QVERIFY(f.model->networkActionReady());

        f.model->setPause(true);
        // While the first toggle is still queued (not yet started), rapid follow-ups
        // cancel the superseded write so only the latest intent executes.
        f.model->setPause(false);
        f.model->setPause(true);
        f.model->setPause(false);
        QVERIFY(f.model->networkActionPending());

        f.settle();
        QCOMPARE(f.writes, std::vector<bool>{true});
        QVERIFY(!f.model->pause());
        QVERIFY(!f.model->networkActionPending());
        QVERIFY(f.model->networkActionError().isEmpty());

        // When a toggle is already executed on Node and waiting to publish, rapid
        // follow-ups coalesce into a single subsequent write.
        f.writes.clear();
        f.model->setPause(true);
        QVERIFY(f.worker.step(execution::WorkerKind::Node));
        f.model->setPause(false);
        f.model->setPause(true);
        f.model->setPause(false);
        f.settle();
        QCOMPARE(f.writes, std::vector<bool>({false, true}));
        QVERIFY(!f.model->pause());
        QVERIFY(!f.model->networkActionPending());
        QVERIFY(f.model->networkActionError().isEmpty());
    }

    void reportsFailureAndMismatchErrors()
    {
        ManualFixture f;
        f.settle();
        QVERIFY(f.model->networkActionReady());

        f.throw_write = true;
        f.model->setPause(true);
        f.settle();
        QVERIFY(!f.model->networkActionPending());
        QVERIFY(!f.model->networkActionError().isEmpty());
        QVERIFY(!f.model->pause());

        f.ignore_write = true;
        f.model->setPause(true);
        f.settle();
        QVERIFY(!f.model->networkActionPending());
        QVERIFY(!f.model->networkActionError().isEmpty());
        QVERIFY(!f.model->pause());

        f.ignore_write = false;
        f.model->setPause(true);
        f.settle();
        QVERIFY(f.model->pause());
        QVERIFY(f.model->networkActionError().isEmpty());
    }

    void closeAndShutdownRefuseFurtherTogglesAndDrain()
    {
        ManualFixture f;
        f.settle();
        QVERIFY(f.model->networkActionReady());

        f.model->close();
        QVERIFY(!f.model->networkActionReady());
        f.model->setPause(true);
        QVERIFY(!f.model->networkActionPending());
        QVERIFY(f.writes.empty());

        f.model->beginShutdown();
        f.settle();
        QVERIFY(f.model->isDrained());
    }

    void realWorkerThreadExecutesOffGuiThread()
    {
        execution::Executor executor{execution::Executor::Config{}};
        auto utility = std::make_shared<execution::WorkerQueue>(executor.makeQueue(execution::WorkerKind::Pool));
        UiServices ui_services{{{}, utility, utility}};
        NetworkNode node;
        std::atomic<bool> active{true};
        std::atomic<QThread*> write_thread{nullptr};
        ConfigureDefaults(node);
        node.get_network_active_fn = [&] { return active.load(); };
        node.set_active = [&](bool value) {
            write_thread.store(QThread::currentThread());
            active.store(value);
        };
        NodeModel::Services services;
        services.status_executor = &executor;
        services.diagnostics = &ui_services;
        NodeModel model{node, true, std::move(services)};
        const auto cleanup = qScopeGuard([&] {
            model.beginShutdown();
            QTRY_VERIFY(model.isDrained());
            ui_services.close();
            utility->close();
            executor.stopAndJoin();
        });
        QTRY_VERIFY(model.networkActionReady());
        model.setPause(true);
        QTRY_VERIFY(model.pause());
        QTRY_VERIFY(!model.networkActionPending());
        QVERIFY(write_thread.load() != nullptr);
        QVERIFY(write_thread.load() != QThread::currentThread());
    }
};

#ifdef BITCOINQML_NO_TEST_MAIN
BITCOINQML_REGISTER_QT_TEST(NetworkCommandTests)
#else
QTEST_MAIN(NetworkCommandTests)
#endif
#include <test_networkcommand.moc>
