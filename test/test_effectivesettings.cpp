// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/effectivesettings.h>
#include <qml/core_settings.h>
#include <common/args.h>
#include <common/settings.h>
#include <init.h>
#include <test/mocks/mocknode.h>
#include <test/qt_test_registry.h>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest/QtTest>
#include <atomic>
#include <limits>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
using namespace effectivesettings;

struct Profile {
    QTemporaryDir directory;
    ArgsManager args;
    MockNode node;

    explicit Profile(const QStringList& options = {}, bool initialize_file = true)
    {
        if (!directory.isValid()) throw std::runtime_error("Settings fixture unavailable");
        SetupServerArgs(args);
        std::vector<std::string> values{
            "settings-test",
            "-regtest",
            "-datadir=" + directory.path().toStdString(),
            "-settings=" + directory.filePath("settings.json").toStdString()};
        for (const auto& option : options) values.push_back(option.toStdString());
        std::vector<const char*> argv;
        argv.reserve(values.size());
        for (const auto& value : values) argv.push_back(value.c_str());
        std::string error;
        if (!args.ParseParameters(int(argv.size()), argv.data(), error)) throw std::runtime_error(error);
        args.SelectConfigNetwork("regtest");
        if (initialize_file && !args.WriteSettingsFile()) throw std::runtime_error("Initial settings fixture write failed");
    }

    void config(const std::string& key, const common::SettingsValue& value)
    {
        args.LockSettings([&](common::Settings& settings) { settings.ro_config["regtest"][key] = {value}; });
    }

    QByteArray bytes() const
    {
        QFile file{directory.filePath("settings.json")};
        if (!file.open(QIODevice::ReadOnly)) throw std::runtime_error("Settings fixture read failed");
        return file.readAll();
    }

    QJsonObject disk() const { return QJsonDocument::fromJson(bytes()).object(); }
};
} // namespace

class EffectiveSettingsTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void reviewHasNoPersistenceOrRuntimeEffects_data()
    {
        QTest::addColumn<bool>("valid");
        QTest::newRow("valid") << true;
        QTest::newRow("invalid-complete-policy") << false;
    }

    void reviewHasNoPersistenceOrRuntimeEffects()
    {
        QFETCH(bool, valid);
        Profile profile;
        if (!valid) profile.config("limitclustersize", int64_t{250});
        const auto bytes = profile.bytes();
        const auto result = ReviewStaged(profile.args, {{{Key::Natpmp, true}, {Key::Mempool, int64_t{9}}}, false});
        QCOMPARE(result.valid, valid);
        QCOMPARE(profile.bytes(), bytes);
        QVERIFY(profile.args.GetPersistentSetting("natpmp").isNull());
        QCOMPARE(profile.node.calls.mapPort.load(), 0);
        QCOMPARE(profile.node.calls.forceSetting.load(), 0);
    }

    void untouchedCommandLinePolicyDoesNotInventPersistenceIntent()
    {
        Profile profile{{"-listen=0"}};
        const auto bytes = profile.bytes();
        const auto result = ReviewStaged(profile.args, {});
        QVERIFY2(result.valid, qPrintable(result.error));
        QCOMPARE(profile.bytes(), bytes);
        QVERIFY(profile.args.GetPersistentSetting("listen").isNull());
        QVERIFY(!Find(result.snapshot, Key::Listen)->editable);
    }

    void brokenUneditedSignerDoesNotBlockNodeSettings()
    {
        Profile profile;
        profile.config("signer", std::string{"/missing/unavailable-signer"});
        const auto result = CommitEdits(profile.node, profile.args, {{Key::Natpmp, true}});
        QCOMPARE(result.outcome, Outcome::Applied);
        QVERIFY(profile.disk().value("natpmp").toBool());
    }

    void unpruningRequiresAnExplicitRecoveryAcknowledgement()
    {
        Profile profile;
        QmlCoreSettings::SetRwSetting(profile.args, "prune", int64_t{550});
        QVERIFY(profile.args.WriteSettingsFile());
        const auto bytes = profile.bytes();
        const auto rejected = CommitEdits(profile.node, profile.args, {{Key::Prune, int64_t{0}}}, false);
        QCOMPARE(rejected.outcome, Outcome::Rejected);
        QVERIFY(rejected.validation.requires_redownload);
        QCOMPARE(profile.bytes(), bytes);
        const auto result = CommitEdits(profile.node, profile.args, {{Key::Prune, int64_t{0}}}, true);
        QCOMPARE(result.outcome, Outcome::Applied);
        QCOMPARE(profile.disk().value("prune").toString(), QStringLiteral("0"));
        QCOMPARE(profile.disk().value("prune-prev").toString(), QStringLiteral("550"));
    }

    // Core clamps -dbcache to its minimum, so -dbcache=0 starts. That
    // command-line value must not block saving an unrelated setting.
    void commandLineDbcacheBelowTheGuiMinimumDoesNotBlockOtherSettings()
    {
        Profile profile{{"-dbcache=0"}};
        const auto result = CommitEdits(profile.node, profile.args, {{Key::Natpmp, true}});
        QVERIFY2(result.outcome == Outcome::Applied, qPrintable(result.error));
        QVERIFY(profile.disk().value("natpmp").toBool());
        QVERIFY(!profile.disk().contains("dbcache"));
    }

    void editedDbcacheBelowTheMinimumIsRejected()
    {
        Profile profile;
        const auto result = CommitEdits(profile.node, profile.args, {{Key::Dbcache, int64_t{2}}});
        QCOMPARE(result.outcome, Outcome::Rejected);
        QVERIFY(result.validation.errors.contains(Key::Dbcache));
    }

    void wholeBatchIsValidatedBeforeAnyMutation()
    {
        Profile profile;
        const auto bytes = profile.bytes();
        const auto result = CommitEdits(
            profile.node, profile.args,
            {{Key::Natpmp, false}, {Key::Proxy, QStringLiteral("999.999.999.999:9050")}});
        QCOMPARE(result.outcome, Outcome::Rejected);
        QVERIFY(result.validation.errors.contains(Key::Proxy));
        QCOMPARE(profile.bytes(), bytes);
        QVERIFY(profile.args.GetPersistentSetting("natpmp").isNull());
        QVERIFY(profile.args.GetPersistentSetting("proxy").isNull());
        QCOMPARE(profile.node.calls.mapPort.load(), 0);
    }

    void startupConstraintFamilies_data()
    {
        QTest::addColumn<int>("scenario");
        QTest::addColumn<bool>("valid");
        QTest::newRow("bind-listen-off") << 0 << false;
        QTest::newRow("whitebind-listen-off") << 1 << false;
        QTest::newRow("explicit-listenonion-listen-off") << 2 << false;
        QTest::newRow("onlynet-onion-explicitly-forbidden") << 3 << false;
        QTest::newRow("onlynet-onion-route-absent") << 4 << false;
        QTest::newRow("cluster250-mempool9") << 5 << false;
        QTest::newRow("cluster250-mempool10") << 6 << true;
        QTest::newRow("default-policy-mempool9") << 7 << true;
        QTest::newRow("zero-mempool") << 8 << true;
        QTest::newRow("prune-txindex") << 9 << false;
        QTest::newRow("prune-reindex-chainstate") << 10 << false;
        QTest::newRow("manual-pruning") << 11 << true;
        QTest::newRow("automatic-prune550") << 12 << true;
        QTest::newRow("automatic-prune549") << 13 << false;
        QTest::newRow("valid-onion-route") << 14 << true;
        QTest::newRow("no-bind-listen-off") << 15 << true;
    }

    void startupConstraintFamilies()
    {
        QFETCH(int, scenario);
        QFETCH(bool, valid);
        Profile profile;
        Edit edit{Key::Listen, false};
        if (scenario == 0) profile.config("bind", std::string{"127.0.0.1"});
        if (scenario == 1) profile.config("whitebind", std::string{"127.0.0.1:18444"});
        if (scenario == 2) profile.config("listenonion", true);
        if (scenario == 3 || scenario == 4 || scenario == 14) {
            profile.config("onlynet", std::string{"onion"});
            profile.config("listenonion", false);
            edit = {scenario == 3 ? Key::Onion : Key::Proxy,
                    scenario == 14 ? QStringLiteral("127.0.0.1:9050") : QStringLiteral("0")};
        }
        if (scenario >= 5 && scenario <= 8) {
            if (scenario <= 6) profile.config("limitclustersize", int64_t{250});
            edit = {Key::Mempool, int64_t{scenario == 6 ? 10 : scenario == 8 ? 0 : 9}};
        }
        if (scenario >= 9 && scenario <= 13) {
            if (scenario == 9) profile.config("txindex", true);
            if (scenario == 10) profile.config("reindex-chainstate", true);
            edit = {Key::Prune, int64_t{scenario == 11 ? 1 : scenario == 13 ? 549 : 550}};
        }
        const auto bytes = profile.bytes();
        const auto result = CommitEdits(profile.node, profile.args, {edit});
        QCOMPARE(result.outcome, valid ? Outcome::Applied : Outcome::Rejected);
        if (!valid) QCOMPARE(profile.bytes(), bytes);
    }

    // #1074: with name lookup disabled, Core cannot resolve a proxy or onion
    // hostname at the next start, so the editor must not save one. With DNS
    // on, resolution happens at startup; a failure there reopens setup.
    void unresolvableProxyHostCannotBeSavedForTheNextStart_data()
    {
        QTest::addColumn<int>("key");
        QTest::addColumn<bool>("dns");
        QTest::addColumn<QString>("value");
        QTest::addColumn<bool>("accepted");
        QTest::newRow("proxy-hostname-dns-off") << int(Key::Proxy) << false << QStringLiteral("nosuchhost.invalid:9050") << false;
        QTest::newRow("onion-hostname-dns-off") << int(Key::Onion) << false << QStringLiteral("nosuchhost.invalid:9050") << false;
        QTest::newRow("proxy-default-port-hostname-dns-off") << int(Key::Proxy) << false << QStringLiteral("localhost") << false;
        QTest::newRow("proxy-numeric-dns-off") << int(Key::Proxy) << false << QStringLiteral("127.0.0.1:9050") << true;
        QTest::newRow("onion-numeric-dns-off") << int(Key::Onion) << false << QStringLiteral("[::1]:9050") << true;
        QTest::newRow("proxy-hostname-dns-on") << int(Key::Proxy) << true << QStringLiteral("nosuchhost.invalid:9050") << true;
        QTest::newRow("onion-hostname-dns-on") << int(Key::Onion) << true << QStringLiteral("nosuchhost.invalid:9050") << true;
    }

    void unresolvableProxyHostCannotBeSavedForTheNextStart()
    {
        QFETCH(int, key);
        QFETCH(bool, dns);
        QFETCH(QString, value);
        QFETCH(bool, accepted);
        Profile profile;
        profile.config("dns", dns);
        const auto field = static_cast<Key>(key);
        const auto name = Name(field);
        const auto bytes = profile.bytes();
        const auto reviewed = ReviewStaged(profile.args, {{{field, value}}, false});
        QCOMPARE(reviewed.valid, accepted);
        QCOMPARE(profile.bytes(), bytes);
        const auto result = CommitEdits(profile.node, profile.args, {{field, value}});
        QCOMPARE(result.outcome, accepted ? Outcome::Applied : Outcome::Rejected);
        if (!accepted) {
            QVERIFY(result.validation.errors.contains(field));
            QCOMPARE(profile.bytes(), bytes);
            QVERIFY(profile.args.GetPersistentSetting(name.toStdString()).isNull());
            return;
        }
        QCOMPARE(profile.disk().value(name).toString(), value);
        QVERIFY(ReviewStaged(profile.args, {}).valid);
    }

    // #594: a per-network proxy from bitcoin.conf survives every editor edit
    // that would negate, broaden or rewrite it; unrelated edits keep Core's list.
    void perNetworkProxySurvivesEveryEditorPath_data()
    {
        QTest::addColumn<int>("scenario");
        QTest::addColumn<bool>("accepted");
        QTest::newRow("switch-off") << 0 << false;
        QTest::newRow("plain-address-broadens") << 1 << false;
        QTest::newRow("resave-shown-entry") << 2 << false;
        QTest::newRow("tor-proxy-edit") << 3 << true;
    }

    void perNetworkProxySurvivesEveryEditorPath()
    {
        QFETCH(int, scenario);
        QFETCH(bool, accepted);
        Profile profile;
        profile.config("proxy", std::string{"127.0.0.1:9050=onion"});
        const auto original = Read(profile.args);
        QVERIFY(original.ready);
        QVERIFY(!Find(original, Key::Proxy)->editable);
        const auto native = profile.args.GetArgs("-proxy");
        const auto bytes = profile.bytes();
        Edit edit{Key::Proxy, QStringLiteral("0")};
        if (scenario == 1) edit = {Key::Proxy, QStringLiteral("127.0.0.2:9051")};
        if (scenario == 2) edit = {Key::Proxy, QStringLiteral("127.0.0.1:9050=onion")};
        if (scenario == 3) edit = {Key::Onion, QStringLiteral("127.0.0.1:9150")};
        const auto result = CommitEdits(profile.node, profile.args, {edit});
        QCOMPARE(result.outcome, accepted ? Outcome::Applied : Outcome::Rejected);
        if (!accepted) {
            QVERIFY(result.validation.errors.contains(Key::Proxy));
            QCOMPARE(profile.bytes(), bytes);
        }
        QVERIFY(!profile.disk().contains("proxy"));
        QVERIFY(!profile.disk().contains("proxy-prev"));
        QCOMPARE(profile.args.GetArgs("-proxy"), native);
        const auto after = Read(profile.args);
        QVERIFY(after.ready);
        const auto* proxy = Find(after, Key::Proxy);
        QVERIFY(!proxy->editable);
        QVERIFY(proxy->information.contains(QStringLiteral("127.0.0.1:9050=onion")));
        QVERIFY(ReviewStaged(profile.args, {}).valid);
    }

    void capturedSnapshotIsConsistentUnderConcurrentMutations()
    {
        Profile profile;
        const auto set = [&](bool first) {
            profile.args.LockSettings([&](common::Settings& values) {
                values.ro_config["regtest"]["listen"] = {first};
                values.ro_config["regtest"]["maxmempool"] = {int64_t{first ? 111 : 222}};
            });
        };
        set(true);
        const auto first = Read(profile.args);
        set(false);
        const auto second = Read(profile.args);
        QVERIFY(first.ready && second.ready);

        std::atomic_bool stop{false};
        std::atomic_int writes{0};
        std::thread writer{[&] {
            while (!stop.load()) {
                set(writes.load() % 2 == 0);
                ++writes;
                std::this_thread::yield();
            }
        }};
        const auto cleanup = qScopeGuard([&] {
            stop = true;
            if (writer.joinable()) writer.join();
        });
        QTRY_VERIFY(writes.load() > 16);

        QString failure;
        std::thread reader{[&] {
            try {
                for (int i = 0; i < 256 && failure.isEmpty(); ++i) {
                    const auto frame = Read(profile.args);
                    if (!frame.ready) {
                        failure = frame.error;
                        break;
                    }
                    const auto* listen = Find(frame, Key::Listen);
                    const auto* expected = (listen && std::get<bool>(listen->effective)) ? &first : &second;
                    for (const auto& field : expected->fields) {
                        const auto* actual = Find(frame, field.key);
                        if (!actual || actual->effective != field.effective
                            || actual->next_start != field.next_start
                            || actual->committed != field.committed) {
                            failure = QStringLiteral("Snapshot mixed values across concurrent configurations");
                            break;
                        }
                    }
                }
            } catch (const std::exception& error) {
                failure = QString::fromUtf8(error.what());
            } catch (...) {
                failure = QStringLiteral("Unexpected Native snapshot exception");
            }
            stop = true;
        }};
        reader.join();
        stop = true;
        writer.join();
        QVERIFY2(failure.isEmpty(), qPrintable(failure));
    }

    void unsupportedProxyListsStayVisibleAndCannotBeErased_data()
    {
        QTest::addColumn<bool>("multiple");
        QTest::newRow("one-network-route") << false;
        QTest::newRow("multiple-network-routes") << true;
    }

    void unsupportedProxyListsStayVisibleAndCannotBeErased()
    {
        QFETCH(bool, multiple);
        Profile profile;
        profile.args.LockSettings([&](common::Settings& values) {
            values.ro_config["regtest"]["proxy"] = {std::string{"127.0.0.1:9050=ipv4"}};
            if (multiple) values.ro_config["regtest"]["proxy"].emplace_back("127.0.0.1:9150=onion");
        });
        const auto original = Read(profile.args);
        const auto* proxy = Find(original, Key::Proxy);
        QVERIFY(proxy);
        QVERIFY(!proxy->editable);
        QVERIFY(proxy->information.contains(QStringLiteral("127.0.0.1:9050=ipv4")));
        if (multiple) QVERIFY(proxy->information.contains(QStringLiteral("127.0.0.1:9150=onion")));
        const auto native = profile.args.GetArgs("-proxy");
        const auto bytes = profile.bytes();
        const auto result = CommitEdits(profile.node, profile.args, {{Key::Proxy, QString{}}});
        QCOMPARE(result.outcome, Outcome::Rejected);
        QCOMPARE(profile.bytes(), bytes);
        QVERIFY(!profile.disk().contains("proxy"));
        QCOMPARE(profile.args.GetArgs("-proxy"), native);
    }

    void structuredProxyConfigurationAllowsOtherSettings_data()
    {
        QTest::addColumn<bool>("multiple");
        QTest::newRow("per-network") << false;
        QTest::newRow("ordered-list") << true;
    }

    void structuredProxyConfigurationAllowsOtherSettings()
    {
        QFETCH(bool, multiple);
        Profile profile;
        profile.args.LockSettings([&](common::Settings& values) {
            auto& proxies = values.ro_config["regtest"]["proxy"];
            proxies = {std::string{"127.0.0.1:9050=ipv4"}};
            if (multiple) {
                proxies.emplace_back("0=onion");
                proxies.emplace_back("127.0.0.1:9150=onion");
            }
        });
        const auto original = Read(profile.args);
        QVERIFY(original.ready);
        QVERIFY(!Find(original, Key::Proxy)->editable);
        const auto routes = profile.args.GetArgs("-proxy");
        const auto reviewed = ReviewStaged(profile.args, {});
        QVERIFY2(reviewed.valid, qPrintable(reviewed.error));
        const auto result = CommitEdits(profile.node, profile.args, {{Key::Natpmp, true}});
        QCOMPARE(result.outcome, Outcome::Applied);
        QVERIFY(profile.disk().value("natpmp").toBool());
        QVERIFY(!profile.disk().contains("proxy"));
        QCOMPARE(profile.args.GetArgs("-proxy"), routes);
        QCOMPARE(profile.node.calls.mapPort.load(), 1);
    }

    void onlyOnionUsesTheOrderedNetworkRoute_data()
    {
        QTest::addColumn<QStringList>("routes");
        QTest::addColumn<QString>("onion");
        QTest::addColumn<bool>("dns");
        QTest::addColumn<bool>("accepted");
        QTest::newRow("ipv4-is-not-onion") << QStringList{"127.0.0.1:9050=ipv4"} << QString{} << true << false;
        QTest::newRow("explicit-onion") << QStringList{"127.0.0.1:9050=onion"} << QString{} << true << true;
        QTest::newRow("later-onion-off") << QStringList{"127.0.0.1:9050", "0=onion"} << QString{} << true << false;
        QTest::newRow("dedicated-onion-override") << QStringList{"127.0.0.1:9050", "0=onion"} << QStringLiteral("127.0.0.1:9150") << true << true;
        QTest::newRow("dedicated-onion-off") << QStringList{"127.0.0.1:9050=onion"} << QStringLiteral("0") << true << false;
        QTest::newRow("ipv4-off-keeps-onion") << QStringList{"127.0.0.1:9050", "0=ipv4"} << QString{} << true << true;
        QTest::newRow("unsupported-network") << QStringList{"127.0.0.1:9050=i2p"} << QString{} << true << false;
        QTest::newRow("hostname-needs-dns") << QStringList{"example.invalid:9050=onion"} << QString{} << false << false;
    }

    void onlyOnionUsesTheOrderedNetworkRoute()
    {
        QFETCH(QStringList, routes);
        QFETCH(QString, onion);
        QFETCH(bool, dns);
        QFETCH(bool, accepted);
        Profile profile;
        profile.config("onlynet", std::string{"onion"});
        profile.config("listen", false);
        profile.config("listenonion", false);
        profile.config("dns", dns);
        if (!onion.isEmpty()) profile.config("onion", onion.toStdString());
        profile.args.LockSettings([&](common::Settings& values) {
            auto& proxies = values.ro_config["regtest"]["proxy"];
            for (const auto& route : routes) proxies.emplace_back(route.toStdString());
        });
        const auto before = profile.bytes();
        const auto result = CommitEdits(profile.node, profile.args, {{Key::Natpmp, true}});
        QCOMPARE(result.outcome, accepted ? Outcome::Applied : Outcome::Rejected);
        QVERIFY(!profile.disk().contains("proxy"));
        if (!accepted) {
            QCOMPARE(profile.bytes(), before);
            QCOMPARE(profile.node.calls.mapPort.load(), 0);
        }
    }

    void nativeScalarLimitsRejectTheWholeBatchBeforeEffects_data()
    {
        QTest::addColumn<int>("key");
        QTest::addColumn<qint64>("value");
        QTest::newRow("mempool-byte-overflow") << int(Key::Mempool) << qint64{std::numeric_limits<int64_t>::max() / 1'000'000 + 1};
        QTest::newRow("prune-byte-overflow") << int(Key::Prune) << qint64{static_cast<int64_t>(std::numeric_limits<uint64_t>::max() / (1024 * 1024)) + 1};
        QTest::newRow("thread-narrowing") << int(Key::Threads) << qint64{int64_t{std::numeric_limits<int>::max()} + 1};
    }

    void nativeScalarLimitsRejectTheWholeBatchBeforeEffects()
    {
        QFETCH(int, key);
        QFETCH(qint64, value);
        Profile profile;
        const auto bytes = profile.bytes();
        const auto result = CommitEdits(profile.node, profile.args, {{Key::Natpmp, true}, {static_cast<Key>(key), int64_t{value}}});
        QCOMPARE(result.outcome, Outcome::Rejected);
        QVERIFY(result.validation.errors.contains(static_cast<Key>(key)));
        QCOMPARE(profile.bytes(), bytes);
        QCOMPARE(profile.node.calls.mapPort.load(), 0);
        QVERIFY(profile.args.GetPersistentSetting("natpmp").isNull());
    }

    void nativeScalarBoundaryChecksDoNotAllocateOrWrite_data()
    {
        QTest::addColumn<int>("key");
        QTest::addColumn<qint64>("value");
        QTest::newRow("mempool-last-representable") << int(Key::Mempool) << qint64{std::numeric_limits<int64_t>::max() / 1'000'000};
        QTest::newRow("prune-last-representable") << int(Key::Prune) << qint64{static_cast<int64_t>(std::numeric_limits<uint64_t>::max() / (1024 * 1024))};
        QTest::newRow("thread-last-representable") << int(Key::Threads) << qint64{std::numeric_limits<int>::max()};
    }

    void nativeScalarBoundaryChecksDoNotAllocateOrWrite()
    {
        QFETCH(int, key);
        QFETCH(qint64, value);
        Profile profile;
        const auto bytes = profile.bytes();
        const auto checked = ReviewStaged(profile.args, {{{static_cast<Key>(key), int64_t{value}}}, false});
        QVERIFY2(checked.valid, qPrintable(checked.error));
        QCOMPARE(profile.bytes(), bytes);
        QCOMPARE(profile.node.calls.mapPort.load(), 0);
        QCOMPARE(profile.node.calls.forceSetting.load(), 0);
    }

    void malformedBatchIsAnEffectFreeRejection_data()
    {
        QTest::addColumn<int>("scenario");
        QTest::newRow("wrong-type") << 0;
        QTest::newRow("duplicate-field") << 1;
        QTest::newRow("oversized-text") << 2;
        QTest::newRow("empty-batch") << 3;
    }

    void malformedBatchIsAnEffectFreeRejection()
    {
        QFETCH(int, scenario);
        Profile profile;
        std::vector<Edit> edits{{Key::Listen, int64_t{1}}};
        if (scenario == 1) edits = {{Key::Listen, false}, {Key::Listen, true}};
        if (scenario == 2) edits = {{Key::Signer, QString(32769, 'x')}};
        if (scenario == 3) edits.clear();
        const auto bytes = profile.bytes();
        const auto result = CommitEdits(profile.node, profile.args, std::move(edits));
        QCOMPARE(result.outcome, Outcome::Rejected);
        QCOMPARE(profile.bytes(), bytes);
        QCOMPARE(profile.node.calls.mapPort.load(), 0);
        QCOMPARE(profile.node.calls.forceSetting.load(), 0);
    }

    void commandLineValueIsReadOnly()
    {
        Profile profile{{"-listen=1"}};
        const auto base = Read(profile.args);
        QVERIFY(!Find(base, Key::Listen)->editable);
        const auto bytes = profile.bytes();
        const auto result = CommitEdits(profile.node, profile.args, {{Key::Listen, false}});
        QCOMPARE(result.outcome, Outcome::Rejected);
        QCOMPARE(profile.bytes(), bytes);
    }

    void explicitEqualValueStillPersistsAnOverride()
    {
        Profile profile;
        const auto base = Read(profile.args);
        QVERIFY(!Find(base, Key::Listen)->has_override);
        const auto result = CommitEdits(profile.node, profile.args, {{Key::Listen, true}});
        QCOMPARE(result.outcome, Outcome::Applied);
        QVERIFY(profile.disk().value("listen").toBool());
        QVERIFY(Find(result.snapshot, Key::Listen)->has_override);
    }

    void walletKeyChangeDoesNotConflictWithCoreSettings()
    {
        Profile profile;
        // Simulate Core updating the "wallet" key in rw_settings on wallet load.
        profile.args.LockSettings([](common::Settings& settings) {
            UniValue wallets{UniValue::VARR};
            wallets.push_back("default");
            settings.rw_settings["wallet"] = std::move(wallets);
        });
        const auto result = CommitEdits(profile.node, profile.args, {{Key::Server, true}});
        QCOMPARE(result.outcome, Outcome::Applied);
        QVERIFY(profile.disk().value("server").toBool());
    }

    void commitEditsReadsAndAppliesAtomically()
    {
        Profile profile;
        const auto result = CommitEdits(profile.node, profile.args, {{Key::Server, true}, {Key::Natpmp, true}});
        QCOMPARE(result.outcome, Outcome::Applied);
        QVERIFY(profile.disk().value("server").toBool());
        QVERIFY(profile.disk().value("natpmp").toBool());
        QCOMPARE(profile.node.calls.mapPort.load(), 1);
    }

    void unrelatedBackendWriteIsPreservedByCommitEdits()
    {
        Profile profile;
        QmlCoreSettings::SetRwSetting(profile.args, "server", true);
        QVERIFY(profile.args.WriteSettingsFile());
        const auto result = CommitEdits(profile.node, profile.args, {{Key::Natpmp, false}});
        QCOMPARE(result.outcome, Outcome::Applied);
        QVERIFY(profile.disk().value("server").toBool());
        QCOMPARE(profile.disk().value("natpmp").toBool(), false);
    }

    void persistenceSurvivesRuntimeFailure_data()
    {
        QTest::addColumn<bool>("standard");
        QTest::newRow("standard") << true;
        QTest::newRow("nonstandard") << false;
    }

    void persistenceSurvivesRuntimeFailure()
    {
        QFETCH(bool, standard);
        Profile profile;
        profile.node.map_port_fn = [standard](bool) {
            if (standard) throw std::runtime_error("Runtime application failed");
            throw 7;
        };
        const auto result = CommitEdits(profile.node, profile.args, {{Key::Natpmp, true}});
        QCOMPARE(result.outcome, Outcome::Uncertain);
        QVERIFY(!result.error.isEmpty());
        QVERIFY(profile.disk().value("natpmp").toBool());
        QCOMPARE(profile.node.calls.mapPort.load(), 1);
        const auto* natpmp = Find(result.snapshot, Key::Natpmp);
        QVERIFY(natpmp);
        QVERIFY(std::get<bool>(natpmp->committed));
    }

    void writeRwSettingsRollsBackMemoryOnDiskFailure()
    {
        Profile profile;
        QVERIFY(QDir{profile.directory.path()}.mkdir("settings.json.tmp"));
        QString error;
        const bool ok = QmlCoreSettings::WriteRwSettings(profile.args, {"server"}, [&] {
            QmlCoreSettings::SetRwSetting(profile.args, "server", true);
            return true;
        }, &error);
        QVERIFY(!ok);
        QVERIFY(!error.isEmpty());
        QVERIFY(profile.args.GetPersistentSetting("server").isNull());
    }

    void independentFileEditCannotBeOverwritten()
    {
        Profile profile;
        QFile file{profile.directory.filePath("settings.json")};
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const auto changed = QJsonDocument{QJsonObject{{"server", true}}}.toJson();
        QCOMPARE(file.write(changed), changed.size());
        file.close();
        const auto result = CommitEdits(profile.node, profile.args, {{Key::Natpmp, false}});
        QCOMPARE(result.outcome, Outcome::Failed);
        QCOMPARE(profile.bytes(), changed);
        QCOMPARE(profile.node.calls.mapPort.load(), 0);
    }

    void unsavedNativeMapIsNotReportedAsCommitted()
    {
        Profile profile;
        QmlCoreSettings::SetRwSetting(profile.args, "server", true);
        const auto snapshot = Read(profile.args);
        QVERIFY(!snapshot.ready);
        QVERIFY(!snapshot.error.isEmpty());
        QVERIFY(profile.args.GetPersistentSetting("server").isTrue());
        QVERIFY(!profile.disk().contains("server"));
    }

    void actualFileWriteFailureRestoresOnlyTheAttemptedKeys()
    {
        Profile profile;
        const auto bytes = profile.bytes();
        QVERIFY(QDir{profile.directory.path()}.mkdir("settings.json.tmp"));
        const auto result = CommitEdits(profile.node, profile.args, {{Key::Server, true}, {Key::Natpmp, false}});
        QCOMPARE(result.outcome, Outcome::Failed);
        QVERIFY(!result.error.isEmpty());
        QCOMPARE(profile.bytes(), bytes);
        QVERIFY(profile.args.GetPersistentSetting("server").isNull());
        QVERIFY(profile.args.GetPersistentSetting("natpmp").isNull());
        QCOMPARE(profile.node.calls.mapPort.load(), 0);
    }

    void disabledPersistenceKeepsAReadableReadOnlySnapshot()
    {
        Profile profile{{"-nosettings"}, false};
        const auto snapshot = Read(profile.args);
        QVERIFY(snapshot.ready);
        QVERIFY(!snapshot.persistence_available);
        for (const auto& field : snapshot.fields) QVERIFY(!field.editable);
        const auto result = CommitEdits(profile.node, profile.args, {{Key::Server, true}});
        QVERIFY(result.outcome != Outcome::Applied);
    }

    void configProxyBlocksProxyEditButAllowsOnionEdit()
    {
        Profile profile;
        profile.config("proxy", std::string{"127.0.0.1:9050"});
        const auto snap = Read(profile.args);
        QVERIFY(snap.ready);
        const auto* proxy = Find(snap, Key::Proxy);
        const auto* onion = Find(snap, Key::Onion);
        QVERIFY(proxy && onion);
        QVERIFY(!proxy->editable);
        QVERIFY(onion->editable);

        const auto rejected = CommitEdits(profile.node, profile.args, {{Key::Proxy, QStringLiteral("10.0.0.1:9050")}});
        QCOMPARE(rejected.outcome, Outcome::Rejected);
        QVERIFY(!profile.disk().contains("proxy"));

        const auto applied = CommitEdits(profile.node, profile.args, {{Key::Onion, QStringLiteral("127.0.0.1:9150")}});
        QCOMPARE(applied.outcome, Outcome::Applied);
        QCOMPARE(profile.disk().value("onion").toString(), QStringLiteral("127.0.0.1:9150"));
        QVERIFY(!profile.disk().contains("proxy"));
    }

    void onlynetOnionIsCaseInsensitiveAndRejectsDisabledProxy()
    {
        Profile profile;
        profile.config("onlynet", std::string{"ONION"});
        profile.config("listen", false);
        profile.config("listenonion", false);
        profile.args.LockSettings([](common::Settings& s) {
            s.rw_settings["proxy"] = common::SettingsValue{"127.0.0.1:9050"};
        });
        QVERIFY(profile.args.WriteSettingsFile());

        const auto disable_proxy = CommitEdits(profile.node, profile.args, {{Key::Proxy, QStringLiteral("0")}});
        QCOMPARE(disable_proxy.outcome, Outcome::Rejected);
        QVERIFY(disable_proxy.validation.errors.contains(Key::Onion));

        const auto disable_onion = CommitEdits(profile.node, profile.args, {{Key::Onion, QStringLiteral("0")}});
        QCOMPARE(disable_onion.outcome, Outcome::Rejected);
        QVERIFY(disable_onion.validation.errors.contains(Key::Onion));
    }

    void directProxyEditsTrimWhitespaceAndRejectNumericHostname()
    {
        Profile profile;
        const auto trimmed = CommitEdits(profile.node, profile.args, {{Key::Onion, QStringLiteral("  127.0.0.1:9150  ")}});
        QCOMPARE(trimmed.outcome, Outcome::Applied);
        QCOMPARE(profile.disk().value("onion").toString(), QStringLiteral("127.0.0.1:9150"));

        QVERIFY(!QmlCoreSettings::ProxyValidationError(QStringLiteral("0")).isEmpty());
        QVERIFY(!QmlCoreSettings::ProxyValidationError(QStringLiteral(" 0 ")).isEmpty());
        QVERIFY(!QmlCoreSettings::ProxyValidationError(QStringLiteral("123:9050")).isEmpty());
    }

    void liveNatpmpUpdatesForcedSettingAndRespectsRunningListen_data()
    {
        QTest::addColumn<bool>("listen");
        QTest::newRow("listening") << true;
        QTest::newRow("not-listening") << false;
    }

    void liveNatpmpUpdatesForcedSettingAndRespectsRunningListen()
    {
        QFETCH(bool, listen);
        Profile profile{listen ? QStringList{} : QStringList{"-listen=0"}};
        // Simulate a stale startup forced_settings entry when listening so we
        // verify toggling natpmp clears it instead of flipping source to Startup.
        if (listen) {
            profile.args.LockSettings([](common::Settings& s) {
                s.forced_settings["natpmp"] = common::SettingsValue{false};
            });
        }
        profile.node.force_setting_fn = [&](const std::string& name, const common::SettingsValue& value) {
            profile.args.LockSettings([&](common::Settings& s) {
                if (value.isNull()) s.forced_settings.erase(name);
                else s.forced_settings[name] = value;
            });
        };
        const auto result = CommitEdits(profile.node, profile.args, {{Key::Natpmp, true}});
        QCOMPARE(result.outcome, Outcome::Applied);
        QCOMPARE(profile.node.calls.forceSetting.load(), listen ? 1 : 0);
        QCOMPARE(profile.node.calls.mapPort.load(), listen ? 1 : 0);
        const auto* natpmp = Find(result.snapshot, Key::Natpmp);
        QVERIFY(natpmp);
        if (listen) {
            QCOMPARE(natpmp->source, Source::Persistent);
            QVERIFY2(natpmp->information.contains(QStringLiteral("Changes apply immediately")),
                     qPrintable(natpmp->information));
        }
        QVERIFY(!natpmp->information.contains(QStringLiteral("confirmed save"), Qt::CaseInsensitive));
    }

    void mempoolClusterPolicyErrorNamesMinimumMB()
    {
        Profile profile;
        const auto result = CommitEdits(profile.node, profile.args, {{Key::Mempool, int64_t{1}}});
        QCOMPARE(result.outcome, Outcome::Rejected);
        QVERIFY(result.validation.errors.contains(Key::Mempool));
        QVERIFY2(result.validation.errors.at(Key::Mempool).contains(QStringLiteral("5 MB")),
                 qPrintable(result.validation.errors.at(Key::Mempool)));
    }
};

BITCOINQML_REGISTER_QT_TEST(EffectiveSettingsTests)
#include <test_effectivesettings.moc>
