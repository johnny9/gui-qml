// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/core_settings_model.h>
#include <test/qt_test_registry.h>

#include <QSignalSpy>
#include <QtTest/QtTest>

namespace {
QVariantMap ReadOnlyStatus(const QString& text = QStringLiteral("Locked by command line"))
{
    return {
        {QStringLiteral("canEdit"), false},
        {QStringLiteral("source"), QStringLiteral("command_line")},
        {QStringLiteral("infoText"), text},
    };
}
} // namespace

class CoreSettingsModelTests : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void typedEntriesUpdateAndNotify()
    {
        QmlCoreSettings::Values initial;
        initial.listen = true;
        initial.prune = true;
        initial.prune_size_gb = 2;
        CoreSettingsModel model{initial};

        auto* listen = qobject_cast<CoreSettingEntryModel*>(model.entry(QStringLiteral("listen")));
        auto* prune = qobject_cast<CoreSettingEntryModel*>(model.entry(QStringLiteral("prune")));
        auto* proxy = qobject_cast<CoreSettingEntryModel*>(model.entry(QStringLiteral("proxy")));
        QVERIFY(listen && prune && proxy);
        QCOMPARE(model.entry(QStringLiteral("unknown")), nullptr);

        QSignalSpy listen_val{listen, &CoreSettingEntryModel::valueChanged};
        QSignalSpy prune_val{prune, &CoreSettingEntryModel::valueChanged};
        QSignalSpy proxy_addr{proxy, &CoreSettingEntryModel::addressChanged};

        // Wrong QVariant types are ignored safely.
        listen->setValue(QStringLiteral("false"));
        QCOMPARE(model.values().listen, true);

        listen->setValue(false);
        QCOMPARE(model.values().listen, false);
        QVERIFY(model.isTouched(QStringLiteral("listen")));
        QCOMPARE(listen_val.size(), 1);

        prune->setValue(10);
        QCOMPARE(model.values().prune_size_gb, 10);
        QVERIFY(model.isTouched(QStringLiteral("prune")));
        QCOMPARE(prune_val.size(), 1);

        proxy->setAddress(QStringLiteral("127.0.0.1:9050"));
        QCOMPARE(model.values().proxy_address, QStringLiteral("127.0.0.1:9050"));
        QCOMPARE(proxy_addr.size(), 1);
    }

    void readOnlyStatusAndReadyGateRejectUserEdits()
    {
        QmlCoreSettings::Values initial;
        initial.listen = true;
        QmlCoreSettings::StatusSnapshot statuses;
        statuses.values.insert(QStringLiteral("listen"), ReadOnlyStatus());
        CoreSettingsModel model{initial, statuses};

        QVERIFY(!model.canEdit(QStringLiteral("listen")));
        QVERIFY(model.canEdit(QStringLiteral("server")));
        QVERIFY(!model.changeListen(false));
        QCOMPARE(model.values().listen, true);
        QVERIFY(!model.isTouched(QStringLiteral("listen")));

        model.setReadyToStart(false);
        QVERIFY(!model.canEdit(QStringLiteral("server")));
        QVERIFY(!model.changeServer(true));
        QCOMPARE(model.values().server, false);

        model.setReadyToStart(true);
        QVERIFY(model.canEdit(QStringLiteral("server")));
        QVERIFY(model.changeServer(true));
        QCOMPARE(model.values().server, true);
    }

    void previewPreservesTouchedAndRejectsStaleContext()
    {
        QmlCoreSettings::Values initial;
        initial.listen = true;
        initial.server = false;
        CoreSettingsModel model{initial};

        QVERIFY(model.changeListen(false));
        const auto revision = model.userRevision();
        QVERIFY(revision > 0);
        const auto context = model.previewContext();

        QmlCoreSettings::Values preview;
        preview.listen = true;
        preview.server = true;

        // Matching context preserves touched listen while updating untouched server.
        QVERIFY(model.applyPreviewValuesPreservingTouched(preview, {}, /*reset_touched=*/false, {}, context));
        QCOMPARE(model.values().listen, false);
        QCOMPARE(model.values().server, true);

        // Stale context is rejected without modifying values.
        model.invalidatePreviewContext();
        QmlCoreSettings::Values stale_preview;
        stale_preview.server = false;
        QVERIFY(!model.applyPreviewValuesPreservingTouched(stale_preview, {}, /*reset_touched=*/false, {}, context));
        QCOMPARE(model.values().server, true);

        // Resetting touched allows a new directory preview to replace prior choices.
        QVERIFY(model.applyPreviewValuesPreservingTouched(preview, {}, /*reset_touched=*/true, {}, model.previewContext()));
        QCOMPARE(model.values().listen, true);
        QVERIFY(!model.isTouched(QStringLiteral("listen")));
    }

    void recommendationRespectsUserRevision()
    {
        QmlCoreSettings::Values initial;
        initial.prune = false;
        CoreSettingsModel model{initial};

        const auto before_user = model.userRevision();
        QVERIFY(model.changePrune(true));
        QVERIFY(model.userRevision() > before_user);

        // Late recommendation captured before the user's edit must be ignored.
        QVERIFY(!model.changePruneRecommendation(false, 2, false, before_user));
        QCOMPARE(model.values().prune, true);

        // Recommendation matching current revision applies.
        QVERIFY(model.changePruneRecommendation(false, 2, false, model.userRevision()));
        QCOMPARE(model.values().prune, false);
    }

    void applyProxyPairCommitsBothAndRespectsReadOnly()
    {
        QmlCoreSettings::Values initial;
        QmlCoreSettings::StatusSnapshot statuses;
        statuses.values.insert(QStringLiteral("proxy"), ReadOnlyStatus());
        CoreSettingsModel model{initial, statuses};

        QVERIFY(model.applyProxyPair(true, QStringLiteral("10.0.0.1:9050"), true, QStringLiteral("127.0.0.1:9150")));
        QCOMPARE(model.values().proxy_enabled, false);
        QCOMPARE(model.values().proxy_address, QString{});
        QCOMPARE(model.values().tor_enabled, true);
        QCOMPARE(model.values().tor_address, QStringLiteral("127.0.0.1:9150"));
    }

    void closeStopsFurtherMutationsAndNotifications()
    {
        CoreSettingsModel model;
        QSignalSpy ops{&model, &CoreSettingsModel::operationChanged};
        model.close();
        QVERIFY(!model.uiOpen());
        QVERIFY(!model.canEdit(QStringLiteral("listen")));
        QVERIFY(!model.changeListen(false));
        QCOMPARE(ops.size(), 0);
    }

    void entryAccessorsCoverAllKeysAndTouchedHelpers()
    {
        QmlCoreSettings::Values initial;
        initial.listen = true;
        initial.natpmp = false;
        initial.server = false;
        initial.prune = true;
        initial.prune_size_gb = 4;
        initial.proxy_enabled = false;
        initial.proxy_address = QStringLiteral("127.0.0.1:9050");
        initial.tor_enabled = false;
        initial.tor_address = QStringLiteral("127.0.0.1:9150");

        QmlCoreSettings::StatusSnapshot statuses;
        statuses.values.insert(QStringLiteral("listen"), QVariantMap{
            {QStringLiteral("canEdit"), true},
            {QStringLiteral("infoText"), QStringLiteral("Editable")},
            {QStringLiteral("createsGuiOverride"), true},
        });
        CoreSettingsModel model{initial, statuses};

        auto* listen = qobject_cast<CoreSettingEntryModel*>(model.entry(QStringLiteral("listen")));
        auto* natpmp = qobject_cast<CoreSettingEntryModel*>(model.entry(QStringLiteral("natpmp")));
        auto* server = qobject_cast<CoreSettingEntryModel*>(model.entry(QStringLiteral("server")));
        auto* prune = qobject_cast<CoreSettingEntryModel*>(model.entry(QStringLiteral("prune")));
        auto* proxy = qobject_cast<CoreSettingEntryModel*>(model.entry(QStringLiteral("proxy")));
        auto* onion = qobject_cast<CoreSettingEntryModel*>(model.entry(QStringLiteral("onion")));
        QVERIFY(listen && natpmp && server && prune && proxy && onion);

        // Read all accessors across every entry key.
        QCOMPARE(listen->value().toBool(), true);
        QCOMPARE(listen->enabled(), true);
        QVERIFY(listen->canEdit());
        QCOMPARE(listen->infoText(), QStringLiteral("Editable"));
        QVERIFY(listen->createsGuiOverride());
        QVERIFY(listen->address().isEmpty());
        QVERIFY(!proxy->defaultAddress().isEmpty());

        QCOMPARE(natpmp->value().toBool(), false);
        QCOMPARE(natpmp->enabled(), false);
        QCOMPARE(server->value().toBool(), false);
        QCOMPARE(server->enabled(), false);
        QCOMPARE(prune->value().toInt(), 4);
        QCOMPARE(prune->enabled(), true);
        QCOMPARE(proxy->value().toString(), QStringLiteral("127.0.0.1:9050"));
        QCOMPARE(proxy->enabled(), false);
        QCOMPARE(proxy->address(), QStringLiteral("127.0.0.1:9050"));
        QCOMPARE(onion->value().toString(), QStringLiteral("127.0.0.1:9150"));
        QCOMPARE(onion->enabled(), false);
        QCOMPARE(onion->address(), QStringLiteral("127.0.0.1:9150"));

        // Mutate through setEnabled / setValue / setAddress for all remaining keys.
        natpmp->setValue(true);
        QCOMPARE(model.values().natpmp, true);
        natpmp->setEnabled(false);
        QCOMPARE(model.values().natpmp, false);

        server->setValue(true);
        QCOMPARE(model.values().server, true);
        server->setEnabled(false);
        QCOMPARE(model.values().server, false);

        listen->setEnabled(false);
        QCOMPARE(model.values().listen, false);

        prune->setEnabled(false);
        QCOMPARE(model.values().prune, false);

        proxy->setEnabled(true);
        QCOMPARE(model.values().proxy_enabled, true);
        proxy->setValue(QStringLiteral("127.0.0.1:9051"));
        QCOMPARE(model.values().proxy_address, QStringLiteral("127.0.0.1:9051"));

        onion->setEnabled(true);
        QCOMPARE(model.values().tor_enabled, true);
        onion->setValue(QStringLiteral("127.0.0.1:9151"));
        QCOMPARE(model.values().tor_address, QStringLiteral("127.0.0.1:9151"));
        onion->setAddress(QStringLiteral("127.0.0.1:9152"));
        QCOMPARE(model.values().tor_address, QStringLiteral("127.0.0.1:9152"));

        // Touched-settings management and prune input discard.
        QVERIFY(model.isTouched(QStringLiteral("onion")));
        model.clearTouched(QStringLiteral("onion"));
        QVERIFY(!model.isTouched(QStringLiteral("onion")));
        model.markTouched(QStringLiteral("server"));
        QVERIFY(model.isTouched(QStringLiteral("server")));
        model.clearTouchedSettings();
        QVERIFY(!model.isTouched(QStringLiteral("server")));
        QVERIFY(!model.isTouched(QStringLiteral("listen")));
        model.setTouchedSettings({QStringLiteral("listen"), QStringLiteral("proxy")});
        QVERIFY(model.isTouched(QStringLiteral("listen")));
        QVERIFY(model.isTouched(QStringLiteral("proxy")));

        model.changePruneTargetText(QStringLiteral("not-a-number"));
        QVERIFY(!model.pruneTargetError().isEmpty());
        model.discardPruneInput();
        QVERIFY(model.pruneTargetError().isEmpty());
    }
};

#ifdef BITCOINQML_NO_TEST_MAIN
BITCOINQML_REGISTER_QT_TEST(CoreSettingsModelTests)
#else
QTEST_MAIN(CoreSettingsModelTests)
#endif
#include <test_core_settings_model.moc>
