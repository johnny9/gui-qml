// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test/integration/runner/test_cases.h>
#include <test/integration/fixture/test_application.h>
#include <test/integration/fixture/test_util.h>
#include <qml/models/desktopwindowbehaviormodel.h>
#include <qml/models/settingsmodel.h>
#include <qml/models/rpcconsolemodel.h>
#include <qml/models/settings_keys.h>
#include <qml/models/nodemodel.h>
#include <node/caches.h>
#include <node/interface_ui.h>
#include <common/args.h>
#include <common/settings.h>
#include <util/fs.h>
#include <util/byte_units.h>
#include <util/translation.h>

#include <atomic>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSettings>
#include <QSignalSpy>
#include <QQuickItem>
#include <QDesktopServices>
#include <QScopeGuard>
#include <QPointer>
#include <QUrl>

#include <stdexcept>
#include <tuple>
#include <map>

class SettingsIntegrationTests : public QObject
{
    Q_OBJECT
    BitcoinQmlApplication& m_app;
    WalletMode m_wallet_mode;
    QList<QUrl> m_opened_urls;

    QObject* openProxySettings()
    {
        if (!qmltest::SelectSettings(m_app, "connection")) return nullptr;
        if (!qmltest::WaitForVisible(m_app, "connectionSettingsPage")) return nullptr;
        if (!qmltest::Click(m_app, "proxySettingsRow")) return nullptr;
        return qmltest::WaitForVisible(m_app, "proxySettingsPage");
    }

    QObject* openDeveloperSettings()
    {
        if (!qmltest::SelectSettings(m_app, "about")) return nullptr;
        if (!qmltest::WaitForVisible(m_app, "aboutSettingsPage")) return nullptr;
        if (!qmltest::Click(m_app, "aboutDeveloperRow")) return nullptr;
        return qmltest::WaitForVisible(m_app, "settingsDeveloper");
    }

    bool commitTextField(const char* name, const QString& text)
    {
        if (!qmltest::SetText(m_app, name, text)) return false;
        QTest::keyClick(m_app.window(), Qt::Key_Return);
        return true;
    }

    // What settings.json holds, without bitcoin.conf values.
    common::SettingsValue savedSetting(const std::string& name)
    {
        fs::path path;
        std::map<std::string, common::SettingsValue> values;
        std::vector<std::string> errors;
        if (!gArgs.GetSettingsPath(&path) || !common::ReadSettings(path, values, errors)) return {};
        const auto found = values.find(name);
        return found == values.end() ? common::SettingsValue{} : found->second;
    }

    QString persistentProxy(const std::string& key)
    {
        const auto value = qmltest::Call(m_app, &interfaces::Node::getPersistentSetting, key);
        return value.isStr() ? QString::fromStdString(value.get_str()) : QString{};
    }

    // Closes the window and waits until shutdown has visibly started.
    void quitAndWaitForShutdownPage()
    {
        QSignalSpy requested{&m_app.nodeModel(), &NodeModel::requestedShutdown};
        m_app.window()->close();
        QTRY_COMPARE(requested.count(), 1);
        QVERIFY(qmltest::WaitForVisible(m_app, "shutdownPage"));
        QTest::qWait(500); // A write admitted by the focus change would land here.
    }
public:
    explicit SettingsIntegrationTests(BitcoinQmlApplication& app, WalletMode wallet_mode)
        : m_app{app}, m_wallet_mode{wallet_mode} {}

public Q_SLOTS:
    void recordOpenedUrl(const QUrl& url) { m_opened_urls.append(url); }

private Q_SLOTS:
    void acceptedSettingsWritePersistsWhenQuittingDuringRuntimeQuestion()
    {
        auto* options = qmltest::Model<SettingsModel>(m_app, "optionsModel");
        auto& node_model = m_app.nodeModel();
        QVERIFY(options);
        QTRY_VERIFY(options->settingsReady());
        QTRY_VERIFY(!options->settingsPending());
        QVERIFY(savedSetting("dbcache").isNull());

        const auto answer = std::make_shared<std::atomic<int>>(-1);
        const auto post = node_model.postNative(execution::WorkerKind::Node);
        QVERIFY(post);
        QVERIFY(post(execution::MakeTask([] {
            return uiInterface.ThreadSafeQuestion(Untranslated("Original question blocking Core"), "",
                                                   CClientUIInterface::MSG_ERROR | CClientUIInterface::BTN_ABORT);
        }, [answer](bool accepted) { answer->store(accepted ? 1 : 0); }, {})));
        const auto close_prompt = qScopeGuard([&] {
            if (node_model.runtimeDialogVisible()) node_model.answerRuntimeDialog(CClientUIInterface::BTN_ABORT);
        });
        QTRY_VERIFY(node_model.runtimeDialogVisible());
        QCOMPARE(answer->load(), -1);

        options->setDbcacheSizeMiB(701);
        QVERIFY(options->settingsPending());
        const auto before_quit = savedSetting("dbcache");
        QVERIFY(before_quit.isNull() || before_quit.getValStr() == "701");
        QSignalSpy requested{&node_model, &NodeModel::requestedShutdown};
        m_app.window()->close();
        QTRY_COMPARE(requested.count(), 1);
        QTRY_COMPARE(answer->load(), 0);
        QTRY_COMPARE(savedSetting("dbcache").getValStr(), std::string{"701"});
    }

    void acceptedSettingsWritePersistsWhenQuittingDuringBlockingRpc()
    {
        auto* options = qmltest::Model<SettingsModel>(m_app, "optionsModel");
        auto* console = qmltest::Model<RpcConsoleModel>(m_app, "rpcConsoleModel");
        QVERIFY(options && console);
        QTRY_VERIFY(options->settingsReady());
        QTRY_VERIFY(!options->settingsPending());
        QVERIFY(savedSetting("dbcache").isNull());
        QVERIFY(openDeveloperSettings());
        QVERIFY(qmltest::WaitForVisible(m_app, "developerDbcacheField"));

        const auto tip = qmltest::Call(m_app, &interfaces::Node::executeRpc,
                                      "getbestblockhash", UniValue{UniValue::VARR}, "").get_str();
        QVERIFY(console->submitNodeCommand(QString::fromStdString("waitfornewblock 0 " + tip)));
        QTRY_VERIFY(qmltest::RpcCommandRunning(m_app, "waitfornewblock"));

        QVERIFY(commitTextField("developerDbcacheField", "700"));
        QTRY_VERIFY(options->settingsPending() || savedSetting("dbcache").getValStr() == "700");
        QVERIFY(console->executing());
        QSignalSpy requested{&m_app.nodeModel(), &NodeModel::requestedShutdown};
        m_app.window()->close();
        QTRY_COMPARE(requested.count(), 1);
        QTRY_COMPARE(savedSetting("dbcache").getValStr(), std::string{"700"});
    }

    void aboutLinkConfirmationCancelsAndReopensWithoutNavigation()
    {
        // Catch accidental launches without opening a real browser.
        QDesktopServices::setUrlHandler(QStringLiteral("https"), this, "recordOpenedUrl");
        const auto restore_handler = qScopeGuard([] { QDesktopServices::unsetUrlHandler(QStringLiteral("https")); });
        QVERIFY(qmltest::SelectSettings(m_app, "about"));
        QPointer<QObject> about{qmltest::WaitForVisible(m_app, "aboutSettingsPage")};
        QVERIFY(about);
        QPointer<QObject> popup;
        for (const auto& [row, link] : {
                 std::pair{"aboutWebsiteRow", "https://bitcoincore.org"},
                 std::pair{"aboutSourceCodeRow", "https://github.com/bitcoin/bitcoin"}}) {
            QVERIFY(qmltest::Click(m_app, row));
            auto* opened = qmltest::WaitForVisible(m_app, "aboutExternalLinkPopup");
            QVERIFY(opened);
            if (popup) QCOMPARE(opened, popup.data());
            popup = opened;
            QTRY_VERIFY(popup->property("opened").toBool());
            QCOMPARE(popup->property("link").toUrl(), QUrl{QString::fromLatin1(link)});
            QVERIFY(qmltest::WaitForVisible(m_app, "externalLinkCancel"));
            QVERIFY(qmltest::WaitForVisible(m_app, "externalLinkConfirm"));
            QVERIFY(qmltest::Click(m_app, "externalLinkCancel"));
            QTRY_VERIFY(!popup->property("visible").toBool());
            QVERIFY(about && about->property("visible").toBool());
            QVERIFY(m_opened_urls.isEmpty());
        }
    }

    // #1114: quitting with a settings edit nobody confirmed drops it; nothing
    // is written during shutdown when focus leaves a number or text field.
    void quitDropsAnUnsavedNumberSettingDraft()
    {
        auto* options = qmltest::Model<SettingsModel>(m_app, "optionsModel");
        QVERIFY(options);
        QTRY_VERIFY(options->settingsReady() && !options->settingsPending());
        QVERIFY(savedSetting("dbcache").isNull());
        QVERIFY(openDeveloperSettings());
        auto* field = qobject_cast<QQuickItem*>(qmltest::WaitForVisible(m_app, "developerDbcacheField"));
        QVERIFY(field);
        QVERIFY(qmltest::SetText(m_app, "developerDbcacheField", "450"));
        QVERIFY(field->hasActiveFocus());
        quitAndWaitForShutdownPage();
        QVERIFY(savedSetting("dbcache").isNull());
    }

    void quitDropsAFocusedTextSettingEdit()
    {
        if (m_wallet_mode == WalletMode::Disabled) {
            QSKIP("Third-party transaction URLs are hidden when wallet support is disabled.");
        }
        auto* options = qmltest::Model<SettingsModel>(m_app, "optionsModel");
        QVERIFY(options);
        QTRY_VERIFY(options->settingsReady() && !options->settingsPending());
        const auto urls_before = QSettings{}.value(SettingsKeys::THIRD_PARTY_TRANSACTION_URLS);
        QVERIFY(qmltest::SelectSettings(m_app, "display"));
        QVERIFY(qmltest::WaitForVisible(m_app, "displaySettingsPage"));
        QVERIFY(qmltest::Click(m_app, "displayTransactionUrlsRow"));
        auto* urls = qobject_cast<QQuickItem*>(qmltest::WaitForVisible(m_app, "thirdPartyTransactionUrlsInput"));
        QVERIFY(urls);
        QVERIFY(qmltest::SetText(m_app, "thirdPartyTransactionUrlsInput", "https://typed.example/tx/%s"));
        QVERIFY(urls->hasActiveFocus());
        quitAndWaitForShutdownPage();
        QCOMPARE(QSettings{}.value(SettingsKeys::THIRD_PARTY_TRANSACTION_URLS), urls_before);
        QCOMPARE(options->thirdPartyTransactionUrls(), urls_before.toString());
    }

    void databaseCacheUsesCoreDefaultAndKeepsExplicitOverride()
    {
        auto* options = qmltest::Model<SettingsModel>(m_app, "optionsModel");
        QVERIFY(options);
        QTRY_VERIFY(options->settingsReady() && !options->settingsPending());
        const auto expected = node::GetDefaultDBCache() / 1_MiB;
        QCOMPARE(options->dbcacheSizeMiB(), int(expected));
        QVERIFY(options->maxDbcacheSizeMiB() >= 1636);
        QVERIFY(qmltest::Call(m_app, &interfaces::Node::getPersistentSetting, "dbcache").isNull());
        QVERIFY(openDeveloperSettings());
        QCOMPARE(qmltest::VisiblePropertyOf(m_app, "developerDbcacheField", "text").toString(), QString::number(expected));
        QVERIFY(commitTextField("developerDbcacheField", "450"));
        QTRY_COMPARE(SettingTo<int64_t>(qmltest::Call(m_app, &interfaces::Node::getPersistentSetting, "dbcache")).value_or(-1), int64_t{450});
        QTRY_VERIFY(!options->settingsPending());
        QCOMPARE(options->dbcacheSizeMiB(), 450);
        QVERIFY(options->developerSettingsDirty());
        QVERIFY(options->restartRequired());
    }

    // #1075: prune=550 from bitcoin.conf survives off/on in Settings -> Storage
    // and saves 550, not the 953 of a GB round trip. The restart notice shows
    // only while the saved target differs from the running one, and leaving
    // pruning warns about rebuilding first.
    void configuredPruneTargetSurvivesToggleAndRestartNotice()
    {
        auto* options = qmltest::Model<SettingsModel>(m_app, "optionsModel");
        QVERIFY(options);
        QTRY_VERIFY(options->settingsReady() && !options->settingsPending());
        QVERIFY(qmltest::SelectSettings(m_app, "storage"));
        QVERIFY(qmltest::WaitForVisible(m_app, "storageSettingsPage"));
        const auto saved_prune = [&] { return savedSetting("prune"); };
        QVERIFY(options->prune());
        QCOMPARE(options->pruneTargetText(), QStringLiteral("550"));
        QCOMPARE(qmltest::VisiblePropertyOf(m_app, "pruneTargetInput", "text").toString(), QStringLiteral("550"));
        QVERIFY(saved_prune().isNull());
        QVERIFY(!options->storageSettingsDirty());

        // Leaving pruning warns about rebuilding before anything is saved.
        QVERIFY(qmltest::Click(m_app, "pruneSwitch"));
        QVERIFY(qmltest::WaitForVisible(m_app, "unpruneConfirmationPopup"));
        QVERIFY(saved_prune().isNull());
        QVERIFY(!options->storageSettingsDirty());
        QVERIFY(qmltest::Click(m_app, "unpruneConfirmationCancel"));
        QTRY_VERIFY(!options->unpruneConfirmationRequired());
        QVERIFY(options->prune());
        QCOMPARE(options->pruneTargetText(), QStringLiteral("550"));
        QVERIFY(saved_prune().isNull());

        // Confirming disables pruning and shows the restart notice.
        QVERIFY(qmltest::Click(m_app, "pruneSwitch"));
        QVERIFY(qmltest::WaitForVisible(m_app, "unpruneConfirmationPopup"));
        QVERIFY(qmltest::Click(m_app, "unpruneConfirmationConfirm"));
        QTRY_VERIFY(!options->settingsPending() && !options->unpruneConfirmationRequired());
        QCOMPARE(SettingTo<int64_t>(saved_prune()).value_or(-1), int64_t{0});
        QVERIFY(!options->prune());
        QVERIFY(options->storageSettingsDirty());

        // Re-enabling restores the exact 550 MiB target and clears the notice.
        QVERIFY(qmltest::Click(m_app, "pruneSwitch"));
        QTRY_VERIFY(!options->settingsPending() && options->prune());
        QCOMPARE(SettingTo<int64_t>(saved_prune()).value_or(-1), int64_t{550});
        QCOMPARE(options->pruneTargetText(), QStringLiteral("550"));
        QVERIFY(!options->storageSettingsDirty());
        QVERIFY(!options->restartRequired());
    }

    // #1075: manual pruning (prune=1) shows as 1, not off; editing and
    // reverting keeps 1, and turning it off asks about rebuilding first.
    void manualPruneIsShownAndTurnsOffOnlyAfterTheRebuildWarning()
    {
        auto* options = qmltest::Model<SettingsModel>(m_app, "optionsModel");
        QVERIFY(options);
        QTRY_VERIFY(options->settingsReady() && !options->settingsPending());
        QVERIFY(qmltest::SelectSettings(m_app, "storage"));
        QVERIFY(qmltest::WaitForVisible(m_app, "storageSettingsPage"));
        const auto saved_prune = [&] { return savedSetting("prune"); };
        QVERIFY(options->prune());
        QCOMPARE(options->pruneTargetText(), QStringLiteral("1"));
        QCOMPARE(qmltest::VisiblePropertyOf(m_app, "pruneTargetInput", "text").toString(), QStringLiteral("1"));
        QVERIFY(!options->storageSettingsDirty());

        QVERIFY(commitTextField("pruneTargetInput", "550"));
        QTRY_VERIFY(!options->settingsPending());
        QCOMPARE(SettingTo<int64_t>(saved_prune()).value_or(-1), int64_t{550});
        QCOMPARE(options->pruneTargetText(), QStringLiteral("550"));
        QVERIFY(options->storageSettingsDirty());

        QVERIFY(commitTextField("pruneTargetInput", "1"));
        QTRY_VERIFY(!options->settingsPending());
        QCOMPARE(SettingTo<int64_t>(saved_prune()).value_or(-1), int64_t{1});
        QCOMPARE(options->pruneTargetText(), QStringLiteral("1"));
        QVERIFY(!options->storageSettingsDirty());

        QVERIFY(qmltest::Click(m_app, "pruneSwitch"));
        QVERIFY(qmltest::WaitForVisible(m_app, "unpruneConfirmationPopup"));
        QCOMPARE(SettingTo<int64_t>(saved_prune()).value_or(-1), int64_t{1});
        QVERIFY(!options->storageSettingsDirty());
        QVERIFY(qmltest::Click(m_app, "unpruneConfirmationConfirm"));
        QTRY_VERIFY(!options->settingsPending() && !options->unpruneConfirmationRequired());
        QCOMPARE(SettingTo<int64_t>(saved_prune()).value_or(-1), int64_t{0});
        QVERIFY(!options->prune());
        QVERIFY(options->storageSettingsDirty());
    }

    void externalPreferencesRefreshTheOpenDisplayAndWindowModels()
    {
        auto* options = qmltest::Model<SettingsModel>(m_app, "optionsModel");
        auto* behavior = qmltest::Model<DesktopWindowBehaviorModel>(m_app, "desktopWindowBehaviorModel");
        QVERIFY(options);
        QVERIFY(behavior);
        QTRY_VERIFY(options->settingsReady());
        QTRY_VERIFY(behavior->settingsReady());
        QVERIFY(qmltest::SelectSettings(m_app, "display"));
        QVERIFY(qmltest::WaitForVisible(m_app, "displaySettingsPage"));
        QObject* picker = nullptr;
        if (m_wallet_mode == WalletMode::Enabled) {
            picker = qmltest::WaitForVisible(m_app, "displayUnitPicker");
            QVERIFY(picker);
        } else {
            QVERIFY(!qmltest::FindVisible(m_app, "displayUnitPicker"));
        }
        {
            QSettings external;
            external.setValue(SettingsKeys::DISPLAY_UNIT, 2);
            external.setValue("fHideTrayIcon", true);
            external.sync();
            QCOMPARE(external.status(), QSettings::NoError);
        }
        if (picker) QTRY_COMPARE(picker->property("currentValue").toInt(), 2);
        QTRY_COMPARE(options->displayUnit(), 2);
        QTRY_VERIFY(!behavior->showTrayIcon());
        QVERIFY(qmltest::SelectSettings(m_app, "window-behavior"));
        QVERIFY(qmltest::WaitForVisible(m_app, "windowBehaviorSettingsPage"));
        QTRY_VERIFY(!qmltest::PropertyOf(m_app, "showTrayIconSwitch", "checked").toBool());
        {
            QSettings external;
            external.remove("fHideTrayIcon");
            external.setValue(SettingsKeys::DISPLAY_UNIT, 0);
            external.sync();
        }
        QTRY_VERIFY(behavior->showTrayIcon());
        QTRY_COMPARE(options->displayUnit(), 0);
    }

    void displayControlsUpdateUnitsAndTranslations()
    {
        QVERIFY(qmltest::SelectSettings(m_app, "display"));
        QVERIFY(qmltest::WaitForVisible(m_app, "displaySettingsPage"));
        for (const auto* row : {"displayThemeRow", "displayBlockStatusSizeRow", "displayMoneyFontRow",
                                "displayLanguageRow"}) {
            auto* object = qmltest::FindVisible(m_app, row);
            QVERIFY2(object, row);
            QCOMPARE(object->property("description").toString(), QString{});
        }
        if (m_wallet_mode == WalletMode::Enabled) {
            for (const auto* row : {"displayUnitRow", "displayTransactionUrlsRow"}) {
                auto* object = qmltest::FindVisible(m_app, row);
                QVERIFY2(object, row);
                QCOMPARE(object->property("description").toString(), QString{});
            }
            QVERIFY(qmltest::Click(m_app, "displayUnitPickerButton"));
            QVERIFY(qmltest::Click(m_app, "displayUnitSAT"));
            auto* picker = qmltest::FindVisible(m_app, "displayUnitPicker");
            QVERIFY(picker);
            QTRY_COMPARE(picker->property("currentValue").toInt(), 3);
            QCOMPARE(picker->property("currentText").toString(), QStringLiteral("sat"));
        } else {
            for (const auto* row : {"displayHideAmountsRow", "displayUnitRow", "displayTransactionUrlsRow"}) {
                QVERIFY2(!qmltest::FindVisible(m_app, row), row);
            }
        }
        QVERIFY(qmltest::Click(m_app, "displayLanguageRow"));
        QVERIFY(qmltest::SetText(m_app, "languageSearch", QString::fromUtf8("español")));
        QVERIFY(qmltest::Click(m_app, "language_es"));
        auto* language_row = qmltest::WaitForVisible(m_app, "displayLanguageRow");
        QVERIFY(language_row);
        QTRY_COMPARE(language_row->property("title").toString(), QStringLiteral("Idioma"));
        if (m_wallet_mode == WalletMode::Enabled) {
            auto* unit_row = qmltest::FindVisible(m_app, "displayUnitRow");
            QVERIFY(unit_row);
            QCOMPARE(unit_row->property("title").toString(), QString::fromUtf8("Unidad de visualización"));
        }
        QVERIFY(qmltest::Click(m_app, "displayLanguageRow"));
        QVERIFY(qmltest::SetText(m_app, "languageSearch", ""));
        QVERIFY(qmltest::Click(m_app, "language_"));
        language_row = qmltest::WaitForVisible(m_app, "displayLanguageRow");
        QVERIFY(language_row);
        QTRY_COMPARE(language_row->property("title").toString(), QStringLiteral("Language"));
    }

    void arabicMirrorsTheLayoutAndALeftToRightLanguageRestoresIt()
    {
        QVERIFY(qmltest::SelectSettings(m_app, "display"));
        QVERIFY(qmltest::WaitForVisible(m_app, "displaySettingsPage"));
        QCOMPARE(qmltest::Find(m_app, "displayLanguageRow")->property("mirrored").toBool(), false);
        const auto select = [&](const QString& search, const char* item) {
            QVERIFY(qmltest::Click(m_app, "displayLanguageRow"));
            QVERIFY(qmltest::SetText(m_app, "languageSearch", search));
            QVERIFY(qmltest::Click(m_app, item));
            QVERIFY(qmltest::WaitForVisible(m_app, "displayLanguageRow"));
        };
        const auto restore = qScopeGuard([&] { select(QString{}, "language_"); });

        select(QStringLiteral("arabic"), "language_ar");
        QTRY_VERIFY(qmltest::Find(m_app, "displayLanguageRow")->property("mirrored").toBool());
        QTRY_COMPARE(qmltest::Find(m_app, "displayLanguageRow")->property("title").toString(), QString::fromUtf8("اللغة"));

        select(QString::fromUtf8("español"), "language_es");
        QTRY_VERIFY(!qmltest::Find(m_app, "displayLanguageRow")->property("mirrored").toBool());
        QTRY_COMPARE(qmltest::Find(m_app, "displayLanguageRow")->property("title").toString(), QStringLiteral("Idioma"));
    }

    void proxyValidationKeepsInvalidDraftsOutOfCoreSettings_data()
    {
        QTest::addColumn<bool>("tor");
        QTest::newRow("default-proxy") << false;
        QTest::newRow("tor-proxy") << true;
    }

    void proxyValidationKeepsInvalidDraftsOutOfCoreSettings()
    {
        QFETCH(bool, tor);
        auto* options = qmltest::Model<SettingsModel>(m_app, "optionsModel");
        QVERIFY(options);
        QVERIFY(openProxySettings());
        const auto key = tor ? "onion" : "proxy";
        const auto toggle = tor ? "torEnableSwitch" : "proxyEnableSwitch";
        const auto address = tor ? "torAddressInput" : "proxyAddressInput";
        const auto original = persistentProxy(key);
        QVERIFY(!options->restartRequired());
        QVERIFY(qmltest::Click(m_app, toggle));
        QVERIFY(qmltest::SetText(m_app, address, "999.999.999.999:9050"));
        QTRY_VERIFY(!qmltest::VisiblePropertyOf(m_app, "proxySettingsSaveButton", "enabled").toBool());
        QCOMPARE(persistentProxy(key), original);
        QVERIFY(!options->restartRequired());
        QCOMPARE(qmltest::VisiblePropertyOf(m_app, address, "text").toString(), QStringLiteral("999.999.999.999:9050"));
        QVERIFY(qmltest::SetText(m_app, address, "127.0.0.1:9050"));
        QTRY_VERIFY(qmltest::VisiblePropertyOf(m_app, "proxySettingsSaveButton", "enabled").toBool());
        QCOMPARE(persistentProxy(key), original);
        QVERIFY(qmltest::Click(m_app, "proxySettingsBackButton"));
        QVERIFY(qmltest::WaitForVisible(m_app, "discardProxyChangesPopup"));
        QVERIFY(qmltest::Click(m_app, "discardProxyChangesConfirmButton"));
        QVERIFY(qmltest::WaitForVisible(m_app, "connectionSettingsPage"));
        QCOMPARE(persistentProxy(key), original);
    }

    void cancellingBackPreservesProxyDraftAndConfirmingDiscardsIt()
    {
        QVERIFY(openProxySettings());
        const auto original = persistentProxy("proxy");
        QVERIFY(qmltest::Click(m_app, "proxyEnableSwitch"));
        QVERIFY(qmltest::SetText(m_app, "proxyAddressInput", "10.0.0.5:9050"));
        QVERIFY(qmltest::Click(m_app, "proxySettingsBackButton"));
        QVERIFY(qmltest::WaitForVisible(m_app, "discardProxyChangesPopup"));
        QVERIFY(qmltest::Click(m_app, "discardProxyChangesCancelButton"));
        QVERIFY(qmltest::WaitForVisible(m_app, "proxySettingsPage"));
        QCOMPARE(qmltest::VisiblePropertyOf(m_app, "proxyAddressInput", "text").toString(), QStringLiteral("10.0.0.5:9050"));
        QVERIFY(qmltest::Click(m_app, "proxySettingsBackButton"));
        QVERIFY(qmltest::WaitForVisible(m_app, "discardProxyChangesPopup"));
        QVERIFY(qmltest::Click(m_app, "discardProxyChangesConfirmButton"));
        QVERIFY(qmltest::WaitForVisible(m_app, "connectionSettingsPage"));
        QCOMPARE(persistentProxy("proxy"), original);
    }

    // #1065: clicking Connection again in the sidebar with an unsaved proxy
    // edit must keep the open proxy page and its draft.
    void reselectingConnectionKeepsTheProxyDraft()
    {
        QVERIFY(openProxySettings());
        const auto original = persistentProxy("proxy");
        QVERIFY(qmltest::Click(m_app, "proxyEnableSwitch"));
        QVERIFY(qmltest::SetText(m_app, "proxyAddressInput", "10.0.0.7:9050"));
        QVERIFY(qmltest::SelectSettings(m_app, "connection"));
        QVERIFY(qmltest::WaitForVisible(m_app, "proxySettingsPage"));
        QTRY_VERIFY(qmltest::TransitionsFinished(m_app.window()));
        QCOMPARE(qmltest::PropertyOf(m_app, "settingsView", "selectedSectionId").toString(), QStringLiteral("connection"));
        QTRY_COMPARE(qmltest::VisiblePropertyOf(m_app, "proxyAddressInput", "text").toString(), QStringLiteral("10.0.0.7:9050"));
        QCOMPARE(persistentProxy("proxy"), original);
        QVERIFY(qmltest::Click(m_app, "proxySettingsBackButton"));
        QVERIFY(qmltest::WaitForVisible(m_app, "discardProxyChangesPopup"));
        QVERIFY(qmltest::Click(m_app, "discardProxyChangesConfirmButton"));
        QVERIFY(qmltest::WaitForVisible(m_app, "connectionSettingsPage"));
        QCOMPARE(persistentProxy("proxy"), original);
    }

    void readOnlyNetworkProxyKeepsOtherSettingsWritable()
    {
        auto* options = qmltest::Model<SettingsModel>(m_app, "optionsModel");
        QVERIFY(options);
        const auto routes = [&] {
            std::map<std::string, std::string> result;
            const auto info = qmltest::Call(m_app, &interfaces::Node::executeRpc, "getnetworkinfo", UniValue{UniValue::VARR}, "");
            for (const auto& network : info.find_value("networks").getValues()) {
                result.emplace(network.find_value("name").get_str(), network.find_value("proxy").get_str());
            }
            return result;
        };
        const auto original = routes();
        QCOMPARE(original.at("ipv4"), std::string{"127.0.0.1:9050"});
        QCOMPARE(original.at("onion"), std::string{});
        QVERIFY(openProxySettings());
        QVERIFY(!qmltest::VisiblePropertyOf(m_app, "proxyEnableSwitch", "enabled").toBool());
        QVERIFY(!qmltest::VisiblePropertyOf(m_app, "proxyAddressInput", "enabled").toBool());
        QVERIFY(qmltest::SelectSettings(m_app, "mempool"));
        QVERIFY(qmltest::WaitForVisible(m_app, "mempoolSizeLimitInput"));
        QVERIFY(commitTextField("mempoolSizeLimitInput", "400"));
        QTRY_VERIFY(!options->settingsPending());
        const auto saved = qmltest::Call(m_app, &interfaces::Node::getPersistentSetting, "maxmempool");
        QVERIFY(saved.isNum());
        QCOMPARE(saved.getInt<int64_t>(), 400);
        QVERIFY(qmltest::Call(m_app, &interfaces::Node::getPersistentSetting, "proxy").isNull());
        QVERIFY(routes() == original);
        QCOMPARE(options->maxMempoolSizeMB(), 400);
        QVERIFY(options->mempoolSettingsDirty());
        QVERIFY(options->restartRequired());
    }

    // #594: an onion-only proxy from bitcoin.conf is shown read-only, a direct
    // edit cannot save over it, and saving another setting keeps Core's routes.
    void configuredPerNetworkProxySurvivesSettingsEdits()
    {
        auto* options = qmltest::Model<SettingsModel>(m_app, "optionsModel");
        QVERIFY(options);
        const auto routes = [&] {
            std::map<std::string, std::string> result;
            const auto info = qmltest::Call(m_app, &interfaces::Node::executeRpc, "getnetworkinfo", UniValue{UniValue::VARR}, "");
            for (const auto& network : info.find_value("networks").getValues()) {
                result.emplace(network.find_value("name").get_str(), network.find_value("proxy").get_str());
            }
            return result;
        };
        const auto original = routes();
        QCOMPARE(original.at("onion"), std::string{"127.0.0.1:9050"});
        QCOMPARE(original.at("ipv4"), std::string{});
        QVERIFY(openProxySettings());
        const auto status = options->coreSettingStatus(QStringLiteral("proxy"));
        QVERIFY(!status.value(QStringLiteral("canEdit")).toBool());
        QVERIFY(status.value(QStringLiteral("infoText")).toString().contains(QStringLiteral("127.0.0.1:9050=onion")));
        QVERIFY(!qmltest::VisiblePropertyOf(m_app, "proxyEnableSwitch", "enabled").toBool());
        QVERIFY(!qmltest::VisiblePropertyOf(m_app, "proxyAddressInput", "enabled").toBool());

        options->setProxyEnabled(false);
        QTRY_VERIFY(!options->settingsPending());
        QVERIFY(savedSetting("proxy").isNull());
        options->setProxyAddress(QStringLiteral("127.0.0.2:9051"));
        options->setProxyEnabled(true);
        QTRY_VERIFY(!options->settingsPending());
        QVERIFY(savedSetting("proxy").isNull());

        QVERIFY(qmltest::SelectSettings(m_app, "mempool"));
        QVERIFY(qmltest::WaitForVisible(m_app, "mempoolSizeLimitInput"));
        QVERIFY(commitTextField("mempoolSizeLimitInput", "400"));
        QTRY_VERIFY(!options->settingsPending());
        QVERIFY(savedSetting("proxy").isNull());
        QVERIFY(savedSetting("proxy-prev").isNull());
        QVERIFY(!options->coreSettingStatus(QStringLiteral("proxy")).value(QStringLiteral("canEdit")).toBool());
        QVERIFY(routes() == original);
    }

    void savingProxyDraftCommitsBothEntries()
    {
        auto* options = qmltest::Model<SettingsModel>(m_app, "optionsModel");
        QVERIFY(options);
        QVERIFY(openProxySettings());
        QVERIFY(qmltest::Click(m_app, "proxyEnableSwitch"));
        QVERIFY(qmltest::SetText(m_app, "proxyAddressInput", "10.0.0.1:9050"));
        QVERIFY(qmltest::Click(m_app, "torEnableSwitch"));
        QVERIFY(qmltest::SetText(m_app, "torAddressInput", "127.0.0.1:9150"));
        QTRY_VERIFY(qmltest::VisiblePropertyOf(m_app, "proxySettingsSaveButton", "enabled").toBool());
        QVERIFY(qmltest::Click(m_app, "proxySettingsSaveButton"));
        QVERIFY(qmltest::WaitForVisible(m_app, "connectionSettingsPage"));
        QTRY_VERIFY(!options->settingsPending());
        QTRY_COMPARE(persistentProxy("proxy"), QStringLiteral("10.0.0.1:9050"));
        QTRY_COMPARE(persistentProxy("onion"), QStringLiteral("127.0.0.1:9150"));
        QVERIFY(options->proxySettingsDirty());
        QVERIFY(options->restartRequired());
    }

    // #1093: when the settings file cannot be written, saving both proxies
    // must persist neither, keep both edits for a retry, and say it failed.
    void proxySaveWriteFailureKeepsBothEditsAndPersistsNothing()
    {
        auto* options = qmltest::Model<SettingsModel>(m_app, "optionsModel");
        QVERIFY(options);
        fs::path settings_path;
        QVERIFY(gArgs.GetSettingsPath(&settings_path));
        const auto settings_file = QString::fromStdString(fs::PathToString(settings_path));
        const auto directory = QFileInfo{settings_file}.absolutePath();
        const auto read_file = [&] { QFile file{settings_file}; return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{}; };
        const auto original_proxy = persistentProxy("proxy"), original_onion = persistentProxy("onion"), original_onion_prev = persistentProxy("onion-prev");
        const auto original_bytes = read_file();

        QVERIFY(openProxySettings());
        QVERIFY(qmltest::Click(m_app, "proxyEnableSwitch"));
        QVERIFY(qmltest::SetText(m_app, "proxyAddressInput", "127.0.0.1:9151"));
        QVERIFY(qmltest::Click(m_app, "torEnableSwitch"));
        QVERIFY(qmltest::SetText(m_app, "torAddressInput", "127.0.0.1:9152"));
        QTRY_VERIFY(qmltest::VisiblePropertyOf(m_app, "proxySettingsSaveButton", "enabled").toBool());

        // Core writes settings.json.tmp next to settings.json and renames it,
        // so a read-only directory fails the one write the save depends on.
        const auto permissions = QFileInfo{directory}.permissions();
        const auto restore = qScopeGuard([&] { QFile::setPermissions(directory, permissions); });
        QVERIFY(QFile::setPermissions(directory, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        {
            QFile probe{QDir{directory}.filePath(QStringLiteral("write-probe"))};
            if (probe.open(QIODevice::WriteOnly)) { probe.close(); probe.remove(); QSKIP("Cannot make the data directory read-only here (running as root?)."); }
        }
        QSignalSpy finished{options, &SettingsModel::proxySaveFinished};
        QVERIFY(qmltest::Click(m_app, "proxySettingsSaveButton"));
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 15'000);
        QVERIFY(QFile::setPermissions(directory, permissions));

        // Reported: the save failed and nothing was persisted.
        QVERIFY(!finished.front().at(0).toBool());
        QVERIFY(!finished.front().at(1).toString().isEmpty());
        QTRY_VERIFY(!options->settingsPending() && !options->proxySavePending());
        // The page stays open with both edits ready for a retry.
        QVERIFY(qmltest::WaitForVisible(m_app, "proxySettingsPage"));
        QVERIFY(!qmltest::VisiblePropertyOf(m_app, "proxySettingsError", "text").toString().isEmpty());
        QCOMPARE(qmltest::VisiblePropertyOf(m_app, "proxyAddressInput", "text").toString(), QStringLiteral("127.0.0.1:9151"));
        QCOMPARE(qmltest::VisiblePropertyOf(m_app, "torAddressInput", "text").toString(), QStringLiteral("127.0.0.1:9152"));
        QVERIFY(qmltest::VisiblePropertyOf(m_app, "proxySettingsSaveButton", "enabled").toBool());
        // Neither the live settings nor the file took half of the change.
        QCOMPARE(persistentProxy("proxy"), original_proxy);
        QCOMPARE(persistentProxy("onion"), original_onion);
        QCOMPARE(persistentProxy("onion-prev"), original_onion_prev);
        QCOMPARE(read_file(), original_bytes);

        // Retrying once the directory is writable saves both.
        QVERIFY(qmltest::Click(m_app, "proxySettingsSaveButton"));
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 2, 30'000);
        QVERIFY(finished.back().at(0).toBool());
        QVERIFY(qmltest::WaitForVisible(m_app, "connectionSettingsPage"));
        QCOMPARE(persistentProxy("proxy"), QStringLiteral("127.0.0.1:9151"));
        QCOMPARE(persistentProxy("onion"), QStringLiteral("127.0.0.1:9152"));
    }

    void windowBehaviorControlsUpdateTheLiveModelAndRetainNavigation()
    {
        auto* behavior = qmltest::Model<DesktopWindowBehaviorModel>(m_app, "desktopWindowBehaviorModel");
        QVERIFY(behavior);
        QTRY_VERIFY(behavior->settingsReady());
        QVERIFY(qmltest::SelectSettings(m_app, "window-behavior"));
        QVERIFY(qmltest::WaitForVisible(m_app, "windowBehaviorSettingsPage"));
        auto* show_tray = qmltest::FindVisible(m_app, "showTrayIconSwitch");
        auto* minimize_to_tray = qmltest::FindVisible(m_app, "minimizeToTraySwitch");
        auto* minimize_on_close = qmltest::FindVisible(m_app, "minimizeOnCloseSwitch");
        QVERIFY(show_tray);
        QVERIFY(minimize_to_tray);
        QVERIFY(minimize_on_close);
        QVERIFY(show_tray->property("checked").toBool());
        QVERIFY(!minimize_to_tray->property("checked").toBool());
        QVERIFY(!minimize_on_close->property("checked").toBool());
        QVERIFY(qmltest::Click(m_app, "showTrayIconSwitch"));
        QTRY_VERIFY(!behavior->showTrayIcon());
        QVERIFY(qmltest::Click(m_app, "showTrayIconSwitch"));
        QTRY_VERIFY(behavior->showTrayIcon());
        QVERIFY(qmltest::Click(m_app, "minimizeOnCloseSwitch"));
        QTRY_VERIFY(behavior->minimizeOnClose());
        QVERIFY(qmltest::SelectSettings(m_app, "about"));
        QVERIFY(qmltest::WaitForVisible(m_app, "aboutSettingsPage"));
        QVERIFY(qmltest::SelectSettings(m_app, "window-behavior"));
        QVERIFY(qmltest::WaitForVisible(m_app, "windowBehaviorSettingsPage"));
        minimize_on_close = qmltest::FindVisible(m_app, "minimizeOnCloseSwitch");
        QVERIFY(minimize_on_close);
        QVERIFY(minimize_on_close->property("checked").toBool());
        // Leave normal window-close semantics for the fixture's shutdown.
        QVERIFY(qmltest::Click(m_app, "minimizeOnCloseSwitch"));
    }

    // #1089: returning a boolean setting to its default over a bitcoin.conf value
    // persists an explicit override instead of deleting the setting and falling
    // back to bitcoin.conf on the next start.
    void returningBooleanSettingToDefaultOverConfigPersistsExplicitOverride()
    {
        auto* options = qmltest::Model<SettingsModel>(m_app, "optionsModel");
        QVERIFY(options);
        QTRY_VERIFY(options->settingsReady() && !options->settingsPending());
        QVERIFY(qmltest::SelectSettings(m_app, "connection"));
        QVERIFY(qmltest::WaitForVisible(m_app, "serverSwitch"));
        QVERIFY(qmltest::VisiblePropertyOf(m_app, "serverSwitch", "checked").toBool());
        QVERIFY(savedSetting("server").isNull());
        QVERIFY(qmltest::Click(m_app, "serverSwitch"));
        QTRY_VERIFY_WITH_TIMEOUT(!options->settingsPending() && !options->server(), 30'000);
        const auto persisted = savedSetting("server");
        QVERIFY(persisted.isBool());
        QCOMPARE(persisted.get_bool(), false);
        QVERIFY(options->connectionSettingsDirty());
        QVERIFY(options->restartRequired());
    }
};

std::unique_ptr<QObject> CreateSettingsTests(BitcoinQmlApplication& app, WalletMode wallet_mode)
{
    return std::make_unique<SettingsIntegrationTests>(app, wallet_mode);
}

QStringList SettingsTestArguments(const QString& selector)
{
    if (selector == QStringLiteral("readOnlyNetworkProxyKeepsOtherSettingsWritable")) return {QStringLiteral("-proxy=127.0.0.1:9050=ipv4")};
    // #1075 / #1089 start from bitcoin.conf, not the command line, so settings.json can override it.
    // The child runs in its own profile directory.
    const auto conf = selector == QStringLiteral("configuredPruneTargetSurvivesToggleAndRestartNotice") ? "prune=550"
        : selector == QStringLiteral("manualPruneIsShownAndTurnsOffOnlyAfterTheRebuildWarning") ? "prune=1"
        : selector == QStringLiteral("configuredPerNetworkProxySurvivesSettingsEdits") ? "proxy=127.0.0.1:9050=onion"
        : selector == QStringLiteral("returningBooleanSettingToDefaultOverConfigPersistsExplicitOverride") ? "server=1"
        : nullptr;
    if (!conf) return {};
    const auto path = QDir::current().absoluteFilePath(QStringLiteral("prune.conf"));
    QFile config{path};
    if (!config.open(QIODevice::WriteOnly | QIODevice::Truncate) || config.write(QByteArray{conf} + '\n') <= 0) {
        throw std::runtime_error("Cannot write the startup configuration");
    }
    return {QStringLiteral("-conf=") + path};
}

#include <test_settings.moc>
