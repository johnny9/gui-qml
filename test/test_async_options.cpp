// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <node/interface_ui.h>
#include <qml/asyncjoin.h>
#include <qml/initexecutor.h>
#include <qml/shutdowncoordinator.h>
#include <qml/models/settingsmodel.h>
#include <qml/models/nodemodel.h>
#include <qml/models/settings_keys.h>
#include <test/mocks/mocknode.h>
#include <test/mocks/manualnodeservices.h>
#include <test/mocks/manualscheduler.h>
#include <test/mocks/testexecutor.h>
#include <chainparams.h>
#include <init.h>
#include <util/translation.h>

#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QtTest/QtTest>

#include <atomic>
#include <stdexcept>

#ifndef BITCOINQML_NO_TEST_MAIN
const TranslateFn G_TRANSLATION_FUN{nullptr};
#endif

namespace {
struct TestSettingsModel : private testutil::OwnedExecutor, public SettingsModel {
    explicit TestSettingsModel(interfaces::Node& node, ArgsManager& args = gArgs, guithread::Post post = {},
                               execution::Queue queue_kind = execution::Queue::Node)
        : SettingsModel(node, executor, args, std::move(post), queue_kind) {}
};
struct ScopedSemaphoreRelease {
    QSemaphore& semaphore;
    ~ScopedSemaphoreRelease() { semaphore.release(); }
};

bool SettleManualOptions(ManualScheduler& transport, std::deque<std::function<void()>>& gui)
{
    for (int turn = 0; turn < 1024; ++turn) {
        transport.drain();
        if (!gui.empty()) {
            auto callback = std::move(gui.front());
            gui.pop_front();
            callback();
            continue;
        }
        return transport.quiescent();
    }
    return false;
}

struct Fixture {
    QTemporaryDir directory;
    ArgsManager args;
    MockNode node;
    QVariantMap saved_settings;
    QString settings_path;
    QString blocked_settings_path;

    Fixture()
    {
        QSettings settings;
        for (const auto& key : settings.allKeys()) saved_settings.insert(key, settings.value(key));
        SetupServerArgs(args, false);
        settings_path = directory.filePath(QStringLiteral("settings.json"));
        blocked_settings_path = directory.filePath(QStringLiteral("blocked-settings"));
        QDir().mkpath(blocked_settings_path);
        args.ForceSetArg("-datadir", directory.path().toStdString());
        args.ForceSetArg("-settings", settings_path.toStdString());
        SelectParams(ChainType::REGTEST);
        args.SelectConfigNetwork("regtest");
        node.get_persistent_setting_fn = [this](const std::string& name) { return args.GetPersistentSetting(name); };
    }
    void blockWrites(bool block)
    {
        args.ForceSetArg("-settings", (block ? blocked_settings_path : settings_path).toStdString());
    }
    ~Fixture()
    {
        QSettings settings;
        settings.clear();
        for (auto it = saved_settings.cbegin(); it != saved_settings.cend(); ++it) settings.setValue(it.key(), it.value());
        settings.sync();
    }
};
} // namespace

class AsyncOptionsTests : public QObject
{
    Q_OBJECT
    QString m_organization;
    QString m_application;
private Q_SLOTS:
    void initTestCase()
    {
        m_organization = QCoreApplication::organizationName();
        m_application = QCoreApplication::applicationName();
        QCoreApplication::setOrganizationName(QStringLiteral("BitcoinQmlTests"));
        QCoreApplication::setApplicationName(QStringLiteral("AsyncOptions"));
    }
    void cleanupTestCase()
    {
        QCoreApplication::setOrganizationName(m_organization);
        QCoreApplication::setApplicationName(m_application);
    }

    void blockedInitialReadLeavesGuiAndGettersResponsive()
    {
        Fixture fixture;
        QSemaphore gate;
        std::atomic<bool> entered{false};
        std::atomic<bool> gui_call{false};
        std::atomic<int> calls{0};
        QThread* gui = QThread::currentThread();
        fixture.node.get_persistent_setting_fn = [&](const std::string& name) {
            if (QThread::currentThread() == gui) gui_call = true;
            if (++calls == 1) { entered = true; gate.acquire(); }
            return fixture.args.GetPersistentSetting(name);
        };
        TestSettingsModel model(fixture.node, fixture.args);
        ScopedSemaphoreRelease release{gate};
        QTRY_VERIFY(entered.load());
        QVERIFY(!model.settingsReady());
        int heartbeats{0};
        QTimer timer;
        connect(&timer, &QTimer::timeout, [&] { ++heartbeats; });
        timer.start(0);
        QTRY_VERIFY(heartbeats > 2);
        for (int i = 0; i < 10; ++i) {
            model.coreSettingStatus(QStringLiteral("unknown"));
            model.coreSettingStatuses();
            model.dataDir();
            model.thirdPartyTransactionLinks(QStringLiteral("txid"));
        }
        QCOMPARE(calls.load(), 1);
        gate.release();
        QTRY_VERIFY(model.settingsReady());
        QVERIFY(!gui_call.load());
        const int loaded_calls = calls.load();
        model.coreSettingStatus(QStringLiteral("unknown"));
        model.coreSettingStatuses();
        QCOMPARE(calls.load(), loaded_calls);
    }

    void shutdownDismissesCoreQuestionBeforeDrainingAcceptedSettingsWrite()
    {
        Fixture fixture;
        testutil::OwnedUiServices owned;
        auto& executor = owned.executor;
        interfaces::Node::QuestionFn question;
        fixture.node.handle_question_fn = [&](interfaces::Node::QuestionFn callback) {
            question = std::move(callback);
            return interfaces::MakeCleanupHandler([] {});
        };
        NodeModel::Services services{};
        services.status_executor = &executor;
        services.diagnostics = &owned.ui_services;
        NodeModel node{fixture.node, true, std::move(services)};
        SettingsModel settings{fixture.node, executor, fixture.args};
        QTRY_VERIFY(settings.settingsReady() && node.notificationsReady());
        QVERIFY(question);
        const int amount = settings.maxMempoolSizeMB() + 10;
        std::atomic_bool interrupt_saw_write{}, dismissed{};
        fixture.node.start_shutdown_fn = [&] {
            interrupt_saw_write = SettingTo<int64_t>(
                fixture.args.GetPersistentSetting("maxmempool")).value_or(0) == amount;
        };
        auto priority = std::make_shared<execution::SerialQueue>(executor.makeQueue(execution::Queue::Priority));
        const auto wait_lifecycle_join = qScopeGuard([] {
            QEventLoop loop;
            bool drained{false};
            WaitForThreadJoins(&loop, [&] { drained = true; loop.quit(); });
            while (!drained) loop.exec();
        });
        QmlInitExecutor lifecycle{fixture.node, priority};
        ShutdownCoordinator guard{lifecycle};
        guard.addStopHook([&] { node.close(); });
        guard.addStopHook([&] { settings.close(); });
        guard.addBeforeInterruptParticipant(&settings, &SettingsModel::shutdownFinished,
                                            [&] { settings.beginShutdown(); });
        guard.addParticipant(&node, &NodeModel::workDrained, [&] { node.beginShutdown(); });
        QSignalSpy finished{&guard, &ShutdownCoordinator::finished};
        auto core = executor.makeQueue(execution::Queue::Node);
        QSemaphore returned;
        QVERIFY(core.post([&] {
            dismissed = !question(Untranslated("Continue?"), "Continue?", CClientUIInterface::BTN_OK);
            returned.release();
        }));
        const auto unblock = qScopeGuard([&] { node.close(); returned.acquire(); });
        QTRY_VERIFY(node.runtimeDialogVisible());
        settings.setMaxMempoolSizeMB(amount);
        QVERIFY(settings.settingsPending());
        QVERIFY(fixture.args.GetPersistentSetting("maxmempool").isNull());
        guard.requestShutdown();
        QTRY_COMPARE(finished.count(), 1);
        QVERIFY(dismissed.load());
        QVERIFY(interrupt_saw_write.load());
        QVERIFY(!node.runtimeDialogVisible());
    }

    void failedWriteRestoresCacheAndPersistentState()
    {
        Fixture fixture;
        TestSettingsModel model(fixture.node, fixture.args);
        QTRY_VERIFY(model.settingsReady());
        const int initial = model.maxMempoolSizeMB();
        fixture.blockWrites(true);
        QSignalSpy mempool_changed(&model, &SettingsModel::maxMempoolSizeMBChanged);
        QSignalSpy language_changed(&model, &SettingsModel::languageChanged);
        model.setMaxMempoolSizeMB(initial + 10);
        QVERIFY(model.settingsPending());
        QTRY_VERIFY(!model.settingsPending());
        QVERIFY(!model.settingsError().isEmpty());
        QVERIFY(!model.mempoolError().isEmpty());
        QCOMPARE(model.maxMempoolSizeMB(), initial);
        QVERIFY(fixture.args.GetPersistentSetting("maxmempool").isNull());
        QVERIFY(!model.mempoolSettingsDirty());
        QCOMPARE(mempool_changed.size(), 2); // Optimistic edit followed by rollback.
        QCOMPARE(mempool_changed.last().first().toInt(), initial);
        QVERIFY(language_changed.empty());
    }

    void observationRetainsTheOriginalFailedSettingsOperation()
    {
        ManualScheduler transport;
        std::deque<std::function<void()>> gui;
        Fixture fixture;
        SettingsModel model{fixture.node, transport.executor(), fixture.args,
            [&](auto turn) { gui.push_back(std::move(turn)); }};
        const auto cleanup = qScopeGuard([&] { model.close(); SettleManualOptions(transport, gui); });
        QVERIFY(SettleManualOptions(transport, gui));
        QVERIFY(model.settingsReady());
        fixture.blockWrites(true);
        const int initial = model.maxMempoolSizeMB();
        model.setMaxMempoolSizeMB(initial + 10);
        QVERIFY(model.settingsPending());
        QVERIFY(SettleManualOptions(transport, gui));
        fixture.blockWrites(false);
        QVERIFY(!model.settingsPending());
        QCOMPARE(model.settingsOperationState(), SettingsModel::SettingsFailed);
        const auto original_id = model.settingsOperationId();
        const auto original_error = model.settingsError();
        QVERIFY(!original_error.isEmpty());
        QCOMPARE(model.maxMempoolSizeMB(), initial);
        QVERIFY(fixture.args.GetPersistentSetting("maxmempool").isNull());

        // An observation can load a fresh snapshot, but is not a successor
        // user intent and must not replace this known failed write receipt.
        QSignalSpy operations{&model, &SettingsModel::settingsOperationChanged};
        const auto forced_before_refresh = fixture.node.calls.forceSetting.load();
        model.refreshDisplaySettings();
        QCOMPARE(model.settingsOperationId(), original_id);
        QCOMPARE(model.settingsOperationState(), SettingsModel::SettingsFailed);
        QCOMPARE(model.settingsError(), original_error);
        QVERIFY(SettleManualOptions(transport, gui));
        QVERIFY(!model.settingsPending());
        QCOMPARE(model.settingsOperationId(), original_id);
        QCOMPARE(model.settingsOperationState(), SettingsModel::SettingsFailed);
        QCOMPARE(model.settingsError(), original_error);
        QCOMPARE(operations.size(), 0);
        QCOMPARE(fixture.node.calls.forceSetting.load(), forced_before_refresh);
        QVERIFY(fixture.args.GetPersistentSetting("maxmempool").isNull());
    }

    void observationFailureKeepsUserOutcomeAndPublishesItsOwnReadError_data()
    {
        QTest::addColumn<bool>("reject_transport");
        QTest::newRow("read-throws") << false;
        QTest::newRow("transport-rejects") << true;
    }

    void observationFailureKeepsUserOutcomeAndPublishesItsOwnReadError()
    {
        QFETCH(bool, reject_transport);
        ManualScheduler transport;
        std::deque<std::function<void()>> gui;
        Fixture fixture;
        const auto reads = std::make_shared<std::atomic<int>>(0);
        const auto throw_read = std::make_shared<std::atomic_bool>(false);
        SettingsModel model{fixture.node, transport.executor(), fixture.args,
            [&](auto turn) { gui.push_back(std::move(turn)); }};
        const auto cleanup = qScopeGuard([&] { model.close(); SettleManualOptions(transport, gui); });
        QVERIFY(SettleManualOptions(transport, gui));
        QVERIFY(model.settingsReady());
        fixture.blockWrites(true);
        model.setMaxMempoolSizeMB(model.maxMempoolSizeMB() + 10);
        QVERIFY(SettleManualOptions(transport, gui));
        fixture.blockWrites(false);
        QCOMPARE(model.settingsOperationState(), SettingsModel::SettingsFailed);
        const auto original_id = model.settingsOperationId();
        const auto original_error = model.settingsError();
        QVERIFY(!original_error.isEmpty());
        const auto original_writes = fixture.node.calls.forceSetting.load();
        throw_read->store(!reject_transport);
        fixture.node.get_persistent_setting_fn = [&fixture, reads, throw_read](const std::string& name) {
            ++*reads;
            if (throw_read->load()) throw std::runtime_error("Observed settings read failed");
            return fixture.args.GetPersistentSetting(name);
        };
        if (reject_transport) transport.reject_core = true;
        QSignalSpy operations{&model, &SettingsModel::settingsOperationChanged};
        QSignalSpy errors{&model, &SettingsModel::settingsErrorChanged};
        model.refreshDisplaySettings();
        QVERIFY(SettleManualOptions(transport, gui));
        QVERIFY(!model.settingsPending());
        QCOMPARE(model.settingsOperationId(), original_id);
        QCOMPARE(model.settingsOperationState(), SettingsModel::SettingsFailed);
        QVERIFY(model.settingsError().startsWith(original_error + QLatin1Char('\n')));
        if (reject_transport) {
            QCOMPARE(reads->load(), 0);
        } else {
            QCOMPARE(reads->load(), 1);
            QVERIFY(model.settingsError().contains(QStringLiteral("Observed settings read failed")));
        }
        QCOMPARE(operations.size(), 0);
        QVERIFY(!errors.empty());
        QCOMPARE(fixture.node.calls.forceSetting.load(), original_writes);

        // A successful fresh read resolves only its own observation diagnostic.
        transport.reject_core = false;
        throw_read->store(false);
        model.refreshDisplaySettings();
        QVERIFY(SettleManualOptions(transport, gui));
        QVERIFY(reads->load() > 0);
        QCOMPARE(model.settingsOperationId(), original_id);
        QCOMPARE(model.settingsOperationState(), SettingsModel::SettingsFailed);
        QCOMPARE(model.settingsError(), original_error);
        QCOMPARE(operations.size(), 0);
        QCOMPARE(fixture.node.calls.forceSetting.load(), original_writes);
        QVERIFY(fixture.args.GetPersistentSetting("maxmempool").isNull());
    }

    void successorIntentOwnsItsErrorWhileEarlierPublicationIsHeld_data()
    {
        QTest::addColumn<int>("earlier");
        QTest::newRow("successful-read") << 0;
        QTest::newRow("throwing-read") << 1;
        QTest::newRow("rejected-read") << 2;
        QTest::newRow("older-user-failure") << 3;
    }

    void successorIntentOwnsItsErrorWhileEarlierPublicationIsHeld()
    {
        QFETCH(int, earlier);
        ManualScheduler transport;
        std::deque<std::function<void()>> gui;
        Fixture fixture;
        SettingsModel model{fixture.node, transport.executor(), fixture.args,
            [&](auto turn) { gui.push_back(std::move(turn)); }};
        const auto cleanup = qScopeGuard([&] { model.close(); SettleManualOptions(transport, gui); });
        QVERIFY(SettleManualOptions(transport, gui));
        QVERIFY(model.settingsReady());
        fixture.blockWrites(true);
        model.setMaxMempoolSizeMB(model.maxMempoolSizeMB() + 5);
        QVERIFY(SettleManualOptions(transport, gui));
        QCOMPARE(model.settingsOperationState(), SettingsModel::SettingsFailed);
        QVERIFY(!model.settingsError().isEmpty());
        const auto original_id = model.settingsOperationId();
        if (earlier == 1) {
            fixture.node.get_persistent_setting_fn = [](const std::string&) -> common::SettingsValue {
                throw std::runtime_error("Old observation failure must not replace its successor");
            };
        }
        if (earlier == 2) transport.reject_core = true;
        if (earlier == 3) {
            model.setMaxMempoolSizeMB(model.maxMempoolSizeMB() + 7);
        } else {
            model.refreshDisplaySettings();
        }
        if (earlier != 2) {
            QVERIFY(transport.step(execution::Queue::Node));
            QVERIFY(transport.step(execution::Queue::Utility));
        }
        QVERIFY(!gui.empty());
        QVERIFY(model.settingsPending());
        transport.reject_core = false;
        fixture.blockWrites(false);
        fixture.node.get_persistent_setting_fn = [&fixture](const std::string& name) { return fixture.args.GetPersistentSetting(name); };
        const auto before_successor = model.settingsOperationId();
        const auto amount = model.maxMempoolSizeMB() + 10;
        QSignalSpy operations{&model, &SettingsModel::settingsOperationChanged};
        model.setMaxMempoolSizeMB(amount);
        QCOMPARE(model.settingsOperationId(), before_successor + 1);
        QVERIFY(model.settingsOperationId() > original_id);
        QCOMPARE(model.settingsOperationState(), SettingsModel::SettingsPending);
        QVERIFY(model.settingsError().isEmpty());
        QCOMPARE(operations.size(), 1);

        // Release the old GUI packet before the successor's result. Neither
        // its old snapshot nor its error owns the newer operation projection.
        auto old_publication = std::move(gui.front());
        gui.pop_front();
        old_publication();
        QCOMPARE(model.settingsOperationId(), before_successor + 1);
        QCOMPARE(model.settingsOperationState(), SettingsModel::SettingsPending);
        QVERIFY(model.settingsError().isEmpty());
        QCOMPARE(operations.size(), 1);
        QVERIFY(SettleManualOptions(transport, gui));
        QVERIFY(!model.settingsPending());
        QCOMPARE(model.settingsOperationState(), SettingsModel::SettingsApplied);
        QVERIFY(model.settingsError().isEmpty());
        QCOMPARE(model.maxMempoolSizeMB(), amount);
        QCOMPARE(fixture.args.GetPersistentSetting("maxmempool").getInt<int>(), amount);
        QCOMPARE(operations.size(), 2);
    }

    void recoveryNotificationCannotApplyAnOldSnapshotToItsReentrantSuccessor()
    {
        ManualScheduler transport;
        std::deque<std::function<void()>> gui;
        Fixture fixture;
        const auto throw_read = std::make_shared<std::atomic_bool>(false);
        QString original_error;
        bool successor_started{false};
        int amount{0};
        fixture.node.get_persistent_setting_fn = [&fixture, throw_read](const std::string& name) {
            if (throw_read->load()) throw std::runtime_error("Recovery observation error");
            return fixture.args.GetPersistentSetting(name);
        };
        SettingsModel model{fixture.node, transport.executor(), fixture.args,
            [&](auto turn) { gui.push_back(std::move(turn)); }};
        const auto cleanup = qScopeGuard([&] { model.close(); SettleManualOptions(transport, gui); });
        QVERIFY(SettleManualOptions(transport, gui));
        QVERIFY(model.settingsReady());
        fixture.blockWrites(true);
        model.setMaxMempoolSizeMB(model.maxMempoolSizeMB() + 5);
        QVERIFY(SettleManualOptions(transport, gui));
        fixture.blockWrites(false);
        original_error = model.settingsError();
        QVERIFY(!original_error.isEmpty());
        const auto original_id = model.settingsOperationId();
        throw_read->store(true);
        model.refreshDisplaySettings();
        QVERIFY(SettleManualOptions(transport, gui));
        QVERIFY(model.settingsError().contains(QStringLiteral("Recovery observation error")));
        throw_read->store(false);
        amount = model.maxMempoolSizeMB() + 10;
        QSignalSpy values{&model, &SettingsModel::maxMempoolSizeMBChanged};
        QSignalSpy operations{&model, &SettingsModel::settingsOperationChanged};
        connect(&model, &SettingsModel::settingsErrorChanged, &model, [&] {
            if (successor_started || !model.uiOpen() || model.settingsError() != original_error) return;
            successor_started = true;
            model.setMaxMempoolSizeMB(amount);
        });
        model.refreshDisplaySettings();
        QVERIFY(SettleManualOptions(transport, gui));
        QVERIFY(successor_started);
        QCOMPARE(model.settingsOperationId(), original_id + 1);
        QCOMPARE(model.settingsOperationState(), SettingsModel::SettingsApplied);
        QVERIFY(!model.settingsPending());
        QVERIFY(model.settingsError().isEmpty());
        QCOMPARE(model.maxMempoolSizeMB(), amount);
        QCOMPARE(fixture.args.GetPersistentSetting("maxmempool").getInt<int>(), amount);
        QVERIFY(!values.empty());
        for (const auto& value : values) QCOMPARE(value.front().toInt(), amount);
        QCOMPARE(operations.size(), 2);
    }

    void savingSettingsOnlyNotifiesChangedValues()
    {
        Fixture fixture;
        TestSettingsModel model(fixture.node, fixture.args);
        QTRY_VERIFY(!model.settingsPending());
        QVERIFY(model.settingsReady());
        QSignalSpy dbcache(&model, &SettingsModel::dbcacheSizeMiBChanged);
        QSignalSpy mempool(&model, &SettingsModel::maxMempoolSizeMBChanged);
        QSignalSpy threads(&model, &SettingsModel::scriptThreadsChanged);
        QSignalSpy data_dir(&model, &SettingsModel::dataDirChanged);
        QSignalSpy defaults(&model, &SettingsModel::dataDirDefaultsChanged);
        QSignalSpy language(&model, &SettingsModel::languageChanged);
        QSignalSpy display_unit(&model, &SettingsModel::displayUnitChanged);
        QSignalSpy urls(&model, &SettingsModel::thirdPartyTransactionUrlsChanged);
        QSignalSpy font_choice(&model, &SettingsModel::moneyFontChoiceChanged);
        QSignalSpy font(&model, &SettingsModel::moneyFontChanged);

        const int unit = (model.displayUnit() + 1) % 4;
        model.setDisplayUnit(unit);
        QTRY_VERIFY(!model.settingsPending());
        QVERIFY2(model.settingsError().isEmpty(), qPrintable(model.settingsError()));
        QCOMPARE(model.displayUnit(), unit);
        QCOMPARE(display_unit.size(), 1); // Saving the optimistic value adds no notification.
        for (const auto* spy : {&dbcache, &mempool, &threads, &data_dir, &defaults,
                               &language, &urls, &font_choice, &font}) {
            QVERIFY(spy->empty());
        }
    }

    void mappingDrainDoesNotBlockGuiOrAcceptMoreCommands()
    {
        Fixture fixture;
        QSemaphore gate;
        std::atomic<bool> entered{false};
        std::atomic<bool> gui_call{false};
        std::atomic<int> calls{0};
        QThread* gui = QThread::currentThread();
        fixture.node.map_port_fn = [&](bool) {
            gui_call = QThread::currentThread() == gui;
            ++calls;
            entered = true;
            gate.acquire();
        };
        TestSettingsModel model(fixture.node, fixture.args);
        ScopedSemaphoreRelease release{gate};
        QTRY_VERIFY(model.settingsReady());
        const bool initial = model.natpmp();
        model.setNatpmp(!initial);
        QTRY_VERIFY(entered.load());
        QVERIFY(model.settingsPending());
        QTRY_COMPARE(model.natpmp(), !initial);
        QSignalSpy drained(&model, &SettingsModel::shutdownFinished);
        // A focused field may emit editingFinished while the window is being
        // disabled, before draining starts. Close admission without emitting
        // signals first; the already accepted mapping must still drain.
        QSignalSpy statuses(&model, &SettingsModel::coreSettingStatusesChanged);
        model.close();
        QCOMPARE(statuses.size(), 0);
        const int mempool = model.maxMempoolSizeMB();
        model.setMaxMempoolSizeMB(mempool + 1);
        QCOMPARE(model.maxMempoolSizeMB(), mempool);
        model.setNatpmp(initial);
        QCOMPARE(model.natpmp(), !initial);
        model.beginShutdown();
        model.beginShutdown();
        int heartbeats{0};
        QTimer timer;
        connect(&timer, &QTimer::timeout, [&] { ++heartbeats; });
        timer.start(0);
        QTRY_VERIFY(heartbeats > 2);
        QCOMPARE(drained.size(), 0);
        gate.release();
        QTRY_COMPARE(drained.size(), 1);
        QCOMPARE(calls.load(), 1);
        QVERIFY(!gui_call.load());
    }

    void queuedTogglesKeepLastRequestedValue()
    {
        Fixture fixture;
        QSemaphore gate;
        std::atomic<int> calls{0};
        fixture.node.map_port_fn = [&](bool) {
            if (++calls == 1) gate.acquire();
        };
        TestSettingsModel model(fixture.node, fixture.args);
        ScopedSemaphoreRelease release{gate};
        QTRY_VERIFY(model.settingsReady());
        const bool initial = model.natpmp();
        model.setNatpmp(!initial);
        QTRY_COMPARE(calls.load(), 1);
        model.setNatpmp(initial);
        QTRY_COMPARE(model.natpmp(), initial);
        gate.release();
        QTRY_VERIFY(!model.settingsPending());
        QCOMPARE(calls.load(), 2);
        QCOMPARE(model.natpmp(), initial);
        QVERIFY(model.settingsError().isEmpty());
        QVERIFY(!model.restartRequired());
    }

    void manualReadWriteOutcomeAndQuietDrain()
    {
        ManualScheduler transport;
        std::deque<std::function<void()>> gui;
        Fixture fixture;
        SettingsModel model{fixture.node, transport.executor(), fixture.args,
            [&](auto turn) { gui.push_back(std::move(turn)); }};
        auto publish = [&] {
            if (gui.empty()) return false;
            auto turn = std::move(gui.front());
            gui.pop_front();
            turn();
            return true;
        };
        QVERIFY(!model.settingsReady());
        QCOMPARE(fixture.node.calls.getPersistentSetting.load(), 0);
        QVERIFY(transport.step(execution::Queue::Node));
        QVERIFY(!model.settingsReady());
        transport.drain();
        QVERIFY(!model.settingsReady());
        QVERIFY(SettleManualOptions(transport, gui));
        QVERIFY(model.settingsReady());
        QVERIFY(!model.settingsPending());
        const int initial = model.maxMempoolSizeMB();
        model.setMaxMempoolSizeMB(initial + 10);
        const auto operation_id = model.settingsOperationId();
        QVERIFY(operation_id);
        QCOMPARE(model.settingsOperationState(), SettingsModel::SettingsPending);
        QVERIFY(transport.step(execution::Queue::Node));
        QCOMPARE(model.settingsOperationState(), SettingsModel::SettingsApplied);
        QCOMPARE(SettingTo<int64_t>(fixture.args.GetPersistentSetting("maxmempool")).value_or(0), int64_t{initial + 10});
        QSignalSpy changes{&model, &SettingsModel::settingsPendingChanged};
        QSignalSpy drained{&model, &SettingsModel::shutdownFinished};
        model.close();
        model.beginShutdown();
        QCOMPARE(drained.size(), 0);
        transport.drain();
        while (publish()) {}
        QCOMPARE(drained.size(), 1);
        QCOMPARE(changes.size(), 0);
        QCOMPARE(model.settingsOperationId(), operation_id);
        QCOMPARE(model.settingsOperationState(), SettingsModel::SettingsApplied);
        transport.drain();
        QVERIFY(transport.quiescent());
    }

    void manualAdmissionFailurePublishesError()
    {
        ManualScheduler transport;
        std::deque<std::function<void()>> gui;
        Fixture fixture;
        SettingsModel model{fixture.node, transport.executor(), fixture.args,
            [&](auto turn) { gui.push_back(std::move(turn)); }};
        auto publish = [&] {
            if (gui.empty()) return false;
            auto turn = std::move(gui.front());
            gui.pop_front();
            turn();
            return true;
        };
        QVERIFY(SettleManualOptions(transport, gui));
        QVERIFY(model.settingsReady());
        transport.reject_core = true;
        model.setMaxMempoolSizeMB(model.maxMempoolSizeMB() + 10);
        QCOMPARE(model.settingsOperationState(), SettingsModel::SettingsFailed);
        QVERIFY(publish());
        QVERIFY(SettleManualOptions(transport, gui));
        QVERIFY(!model.settingsPending());
        QVERIFY(!model.settingsError().isEmpty());
        model.close();
        transport.drain();
        QVERIFY(transport.quiescent());
    }

    // #1136: transaction explorer links are derived synchronously from the
    // current setting, filter disallowed schemes, and update immediately when
    // the setting changes.
    void thirdPartyTransactionLinksFollowSettingAndFilterSchemes()
    {
        ManualScheduler transport;
        std::deque<std::function<void()>> gui;
        Fixture fixture;
        QSettings settings;
        settings.setValue(SettingsKeys::THIRD_PARTY_TRANSACTION_URLS,
                          "https://one.example/tx/%s|file://host/%s|javascript:alert(%s)");
        settings.sync();
        SettingsModel model{fixture.node, transport.executor(), fixture.args,
            [&](auto turn) { gui.push_back(std::move(turn)); }};
        QVERIFY(SettleManualOptions(transport, gui));
        QVERIFY(model.settingsReady());
        const auto core_submissions = transport.coreSubmissions();

        auto links = model.thirdPartyTransactionLinks(QStringLiteral("tx123"));
        QCOMPARE(links.size(), 1);
        QCOMPARE(links.first().toMap().value(QStringLiteral("host")).toString(), QStringLiteral("one.example"));
        QCOMPARE(links.first().toMap().value(QStringLiteral("url")).toString(), QStringLiteral("https://one.example/tx/tx123"));
        QCOMPARE(transport.coreSubmissions(), core_submissions);

        model.setThirdPartyTransactionUrls(QStringLiteral("https://two.example/tx/%s"));
        links = model.thirdPartyTransactionLinks(QStringLiteral("tx123"));
        QCOMPARE(links.size(), 1);
        QCOMPARE(links.first().toMap().value(QStringLiteral("url")).toString(), QStringLiteral("https://two.example/tx/tx123"));

        model.setThirdPartyTransactionUrls(QString{});
        QVERIFY(model.thirdPartyTransactionLinks(QStringLiteral("tx123")).isEmpty());

        model.setThirdPartyTransactionUrls(QStringLiteral("https://three.example/tx/%s"));
        links = model.thirdPartyTransactionLinks(QStringLiteral("tx123"));
        QCOMPARE(links.size(), 1);
        QCOMPARE(links.first().toMap().value(QStringLiteral("url")).toString(), QStringLiteral("https://three.example/tx/tx123"));
        QVERIFY(SettleManualOptions(transport, gui));
        model.close();
        QVERIFY(SettleManualOptions(transport, gui));
    }

    void trackedOptionsIntentSurvivesQuietCloseAndDrainsBeforeShutdownFinished()
    {
        using execution::Queue;
        Fixture fixture;
        ManualNodeServices env;
        SettingsModel model{fixture.node, env.executor(), fixture.args, env.post()};
        const auto dispose = qScopeGuard([&] {
            model.beginShutdown();
            QVERIFY(DrainManualNodeTurns(env));
        });
        QVERIFY(DrainManualNodeTurns(env));
        QVERIFY(model.settingsReady());
        QVERIFY(!model.settingsPending());

        const bool requested = !model.natpmp();
        int mapping_calls{0};
        fixture.node.map_port_fn = [&](bool value) { QCOMPARE(value, requested); ++mapping_calls; };
        model.setNatpmp(requested);
        const auto operation_id = model.settingsOperationId();
        QVERIFY(operation_id);
        QCOMPARE(model.settingsOperationState(), SettingsModel::SettingsPending);
        QCOMPARE(mapping_calls, 0);

        QSignalSpy drained{&model, &SettingsModel::shutdownFinished};
        QSignalSpy values{&model, &SettingsModel::natpmpChanged};
        model.close();
        model.beginShutdown();
        QCOMPARE(drained.size(), 0);

        QVERIFY(env.step(Queue::Node));
        QCOMPARE(mapping_calls, 1);
        QCOMPARE(SettingToBool(fixture.args.GetPersistentSetting("natpmp")).value_or(!requested), requested);
        QCOMPARE(model.settingsOperationId(), operation_id);
        QCOMPARE(model.settingsOperationState(), SettingsModel::SettingsApplied);
        QVERIFY(DrainManualNodeTurns(env));
        QCOMPARE(drained.size(), 1);
        QCOMPARE(values.size(), 0);
        QCOMPARE(mapping_calls, 1);
    }

    void legacyLanguageMatchesStartupFallback_data()
    {
        QTest::addColumn<QString>("chain_language");
        QTest::addColumn<QVariant>("gui_language");
        QTest::addColumn<QString>("cli_language");
        QTest::addColumn<QString>("expected");
        QTest::newRow("legacy-chain") << QStringLiteral("es") << QVariant{} << QString{} << QStringLiteral("es");
        QTest::newRow("legacy-default") << QString{} << QVariant{} << QString{} << QStringLiteral("es");
        QTest::newRow("explicit-system-default") << QStringLiteral("es") << QVariant{QString{}} << QString{} << QString{};
        QTest::newRow("explicit-current-language") << QStringLiteral("de") << QVariant{QStringLiteral("es")} << QString{} << QStringLiteral("es");
        QTest::newRow("command-line") << QStringLiteral("es") << QVariant{} << QStringLiteral("de") << QStringLiteral("de");
    }

    void legacyLanguageMatchesStartupFallback()
    {
        QFETCH(QString, chain_language);
        QFETCH(QVariant, gui_language);
        QFETCH(QString, cli_language);
        QFETCH(QString, expected);
        Fixture fixture;
        fixture.args.ForceSetArg("-regtest", "1");
        if (!cli_language.isEmpty()) fixture.args.ForceSetArg("-lang", cli_language.toStdString());
        QSettings current;
        current.remove(SettingsKeys::LANGUAGE);
        if (gui_language.isValid()) current.setValue(SettingsKeys::LANGUAGE, gui_language);
        current.sync();
        QString legacy_organization = QStringLiteral("Bitcoin");
#ifdef Q_OS_MACOS
        if (QSettings::defaultFormat() == QSettings::NativeFormat) legacy_organization = QStringLiteral("bitcoin.org");
#endif
        QSettings legacy_chain(QSettings::defaultFormat(), QSettings::UserScope, legacy_organization, QStringLiteral("Bitcoin-Qt-regtest"));
        QSettings legacy_default(QSettings::defaultFormat(), QSettings::UserScope, legacy_organization, QStringLiteral("Bitcoin-Qt"));
        const QVariant old_chain = legacy_chain.value(SettingsKeys::LANGUAGE);
        const QVariant old_default = legacy_default.value(SettingsKeys::LANGUAGE);
        const auto restore_legacy = qScopeGuard([&] {
            if (old_chain.isValid()) legacy_chain.setValue(SettingsKeys::LANGUAGE, old_chain);
            else legacy_chain.remove(SettingsKeys::LANGUAGE);
            if (old_default.isValid()) legacy_default.setValue(SettingsKeys::LANGUAGE, old_default);
            else legacy_default.remove(SettingsKeys::LANGUAGE);
            legacy_chain.sync();
            legacy_default.sync();
        });
        if (chain_language.isEmpty()) legacy_chain.remove(SettingsKeys::LANGUAGE);
        else legacy_chain.setValue(SettingsKeys::LANGUAGE, chain_language);
        legacy_default.setValue(SettingsKeys::LANGUAGE, QStringLiteral("es"));
        legacy_chain.sync();
        legacy_default.sync();
        TestSettingsModel model(fixture.node, fixture.args);
        QSignalSpy changed(&model, &SettingsModel::languageChanged);
        QTRY_VERIFY(model.settingsReady());
        QCOMPARE(model.language(), expected);
        QCOMPARE(changed.size(), expected.isEmpty() ? 0 : 1);
        if (gui_language.isValid() || !cli_language.isEmpty()) return;

        model.setLanguage(QString{});
        QTRY_VERIFY(!model.settingsPending());
        QVERIFY2(model.settingsError().isEmpty(), qPrintable(model.settingsError()));
        QCOMPARE(model.language(), QString{});
        QCOMPARE(changed.size(), 2);
        QVERIFY(current.contains(SettingsKeys::LANGUAGE));
        QCOMPARE(current.value(SettingsKeys::LANGUAGE).toString(), QString{});
        QCOMPARE(QString::fromStdString(fixture.args.GetArg("-lang", "")), QString{});

        ArgsManager restarted_args;
        SetupServerArgs(restarted_args, false);
        restarted_args.ForceSetArg("-datadir", fixture.directory.path().toStdString());
        restarted_args.ForceSetArg("-settings", fixture.directory.filePath("settings.json").toStdString());
        restarted_args.ForceSetArg("-regtest", "1");
        restarted_args.SelectConfigNetwork("regtest");
        std::vector<std::string> errors;
        QVERIFY(restarted_args.ReadSettingsFile(&errors));
        MockNode restarted_node;
        restarted_node.get_persistent_setting_fn = [&](const std::string& name) { return restarted_args.GetPersistentSetting(name); };
        TestSettingsModel restarted(restarted_node, restarted_args);
        QTRY_VERIFY(restarted.settingsReady());
        QCOMPARE(restarted.language(), QString{});
    }
};

#ifdef BITCOINQML_NO_TEST_MAIN
#include <test/qt_test_registry.h>
BITCOINQML_REGISTER_QT_TEST(AsyncOptionsTests)
#else
QTEST_MAIN(AsyncOptionsTests)
#endif
#include <test_async_options.moc>
