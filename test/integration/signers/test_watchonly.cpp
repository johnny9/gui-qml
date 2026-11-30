// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test/mocks/walletcreationtest.h>
#include <test/mocks/sendtest.h>
#include <test/mocks/preparationtest.h>
#include <test/mocks/walletvalidationtest.h>
#include <test/mocks/psbtactiontest.h>
#include <test/integration/runner/test_cases.h>
#include <test/integration/fixture/test_wallet.h>
#include <qml/models/psbtqmlmodel.h>
#include <qml/models/walletbackupinterface.h>
#include <qml/models/signertransaction.h>
#include <qml/models/settingsmodel.h>
#include <base58.h>
#include <key_io.h>
#include <pubkey.h>
#include <rpc/util.h>

#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QDir>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QStandardPaths>
#include <QTcpSocket>
#include <QScopeGuard>

#include <limits>

namespace {
class SignerProcessFixture {
public:
    QTemporaryDir directory;
    QString state, entered, log, script;
    QJsonArray receive, internal;
    SignerProcessFixture()
    {
        if (!directory.isValid()) throw std::runtime_error("Signer fixture directory unavailable");
        state = directory.filePath("state.json"); entered = directory.filePath("entered.json"); log = directory.filePath("calls.jsonl"); script = directory.filePath("signer.py");
        QFile output{script}; if (!output.open(QIODevice::WriteOnly)) throw std::runtime_error("Signer fixture script unavailable");
        const QByteArray source{R"py(import json
from pathlib import Path
import socket
import sys

state = json.loads(Path(sys.argv[1]).read_text())
command = "getdescriptors" if "getdescriptors" in sys.argv[2:] else "enumerate" if "enumerate" in sys.argv[2:] else "unknown"
requested = sys.argv[sys.argv.index("--fingerprint") + 1] if "--fingerprint" in sys.argv else ""
with open(state["log"], "a", encoding="utf8") as output:
    output.write(json.dumps({"command": command, "requested": requested, "fingerprint": state["fingerprint"]}) + "\n")
if (command == "enumerate" and state["hold"]) or (command == "getdescriptors" and state["hold_descriptors"]):
    with socket.socket() as server:
        server.bind(("127.0.0.1", 0))
        server.listen(1)
        server.settimeout(20)
        # The test polls for this file and reads it at once: publish it
        # complete by renaming, never as an empty file being written.
        entered = Path(state["entered"])
        partial = entered.with_name(entered.name + ".partial")
        partial.write_text(json.dumps({"port": server.getsockname()[1], "command": command, "requested": requested}))
        partial.replace(entered)
        connection, _ = server.accept()
        with connection:
            connection.settimeout(20)
            if connection.recv(1) != b"x":
                raise RuntimeError("Expected explicit fixture release")
    if command == "getdescriptors":
        state = json.loads(Path(sys.argv[1]).read_text())
if command == "getdescriptors":
    if requested != state["fingerprint"]:
        print(json.dumps({"error": "The captured key origin is not available on this signer."}))
    else:
        print(json.dumps({"receive": state["receive"], "internal": state["internal"]}))
elif command == "enumerate":
    if state["error"]:
        print(json.dumps([{"fingerprint": state["fingerprint"], "error": state["error"]}]))
    else:
        print(json.dumps([{"fingerprint": state["fingerprint"], "model": "Test signer device"}]))
else:
    raise RuntimeError("Unexpected fixture command")
)py"};
        if (output.write(source) != source.size()) throw std::runtime_error("Signer fixture script write failed");
        output.close(); set(false, "00000001", {});
    }
    QString command() const {
        const auto python = QStandardPaths::findExecutable(QStringLiteral("python3"));
        if (python.isEmpty() || python.contains(QLatin1Char(' ')) || script.contains(QLatin1Char(' '))) throw std::runtime_error("Core's signer command format requires a Python executable/script without spaces");
        return python + QLatin1Char(' ') + script + QLatin1Char(' ') + state;
    }
    void set(bool hold, const QString& fingerprint, const QString& error, bool hold_descriptors = false) {
        const QJsonObject value{{"hold", hold}, {"fingerprint", fingerprint}, {"error", error}, {"log", log}, {"entered", entered}, {"hold_descriptors", hold_descriptors}, {"receive", receive}, {"internal", internal}};
        QFile output{state}; if (!output.open(QIODevice::WriteOnly | QIODevice::Truncate)) throw std::runtime_error("Signer state unavailable");
        const auto json = QJsonDocument{value}.toJson(); if (output.write(json) != json.size()) throw std::runtime_error("Signer state write failed");
    }
    int calls() const { QFile input{log}; if (!input.open(QIODevice::ReadOnly)) return 0; return input.readAll().count('\n'); }
    bool release() const {
        QFile input{entered}; if (!input.open(QIODevice::ReadOnly)) return false;
        const auto port = QJsonDocument::fromJson(input.readAll()).object().value("port").toInt(); if (!port) return false;
        QTcpSocket socket; socket.connectToHost(QHostAddress::LocalHost, quint16(port));
        if (!QTest::qWaitFor([&] { return socket.state() == QAbstractSocket::ConnectedState; }, 5000)) return false;
        if (socket.write("x", 1) != 1) return false;
        return QTest::qWaitFor([&] { return socket.bytesToWrite() == 0; }, 5000);
    }
};
struct DescriptorFamily {
    QString fingerprint;
    QJsonArray receive, internal;
    QStringList strings;
};
DescriptorFamily ReadDescriptorFamily(BitcoinQmlApplication& app, const QString& wallet)
{
    DescriptorFamily family;
    const auto response = qmltest::Rpc(app, "listdescriptors", {}, wallet);
    for (const auto& entry : response.find_value("descriptors").getValues()) {
        const auto descriptor = QString::fromStdString(entry.find_value("desc").get_str());
        const auto origin = QRegularExpression{QStringLiteral("\\[([0-9a-fA-F]{8})/")}.match(descriptor).captured(1).toLower();
        if (origin.isEmpty()) throw std::runtime_error("Missing public descriptor origin in fixture");
        if (!family.fingerprint.isEmpty() && family.fingerprint != origin) throw std::runtime_error("Fixture has multiple key-origin hints");
        family.fingerprint = origin; family.strings.push_back(descriptor);
        (entry.find_value("internal").get_bool() ? family.internal : family.receive).push_back(descriptor);
    }
    family.strings.sort();
    return family;
}
QString ReceiveXpub(BitcoinQmlApplication& app, const QString& wallet)
{
    const auto descriptors = qmltest::Rpc(app, "listdescriptors", {}, wallet);
    for (const auto& entry : descriptors.find_value("descriptors").getValues()) {
        const auto descriptor = QString::fromStdString(entry.find_value("desc").get_str());
        if (!descriptor.startsWith("wpkh(") || entry.find_value("internal").get_bool()) continue;
        return QRegularExpression{QStringLiteral("([tx]pub[A-Za-z0-9]+)")}.match(descriptor).captured(1);
    }
    return {};
}
bool Contains(const UniValue& names, const std::string& name)
{
    for (const auto& value : names.getValues()) {
        if ((value.isStr() ? value.get_str() : value.find_value("name").get_str()) == name) return true;
    }
    return false;
}
// The view-only import form, from the wallet picker to the ready page.
bool CreateViewOnly(BitcoinQmlApplication& app, const QString& name, const QString& text, const char* birth = nullptr, const char* type = nullptr)
{
    if (!qmltest::Click(app, "walletBadge") || !qmltest::Click(app, "walletSelectAddWalletButton") || !qmltest::Click(app, "walletTypeViewOnly")) return false;
    if (!qmltest::SetText(app, "createWalletNameInput", name) || !qmltest::SetText(app, "watchOnlyXpubInput", text)) return false;
    if (type && !qmltest::Click(app, type)) return false;
    if (birth && !qmltest::Click(app, birth)) return false;
    if (!QTest::qWaitFor([&] { auto* button = qmltest::Find(app, "createWalletFormCreateButton"); return button && button->property("enabled").toBool(); }, 10'000)) return false;
    // Only a key without its type asks for one, and only undated descriptors ask for a date.
    if (!type && qmltest::Find(app, "watchOnlyAddressType")->property("visible").toBool()) return false;
    if (!birth && qmltest::Find(app, "watchOnlyBirthDate")->property("visible").toBool()) return false;
    if (!qmltest::Click(app, "createWalletFormCreateButton") || !qmltest::WaitForVisible(app, "walletCreationReadyPage")) return false;
    return qmltest::Click(app, "createWalletReadyDoneButton") && qmltest::WaitForWallet(app, name);
}
struct HotWallet { QString taproot, segwit; };
// Taproot and SegWit payments to a wallet, made before any view-only import.
HotWallet FundHotWallet(BitcoinQmlApplication& app)
{
    if (!qmltest::CreateWallet(app, "hot")) throw std::runtime_error{"Hot wallet unavailable"};
    HotWallet hot{qmltest::NewAddress(app, "hot", "bech32m"), qmltest::NewAddress(app, "hot", "bech32")};
    qmltest::Rpc(app, "generatetoaddress", qmltest::Json("[101,\"" + hot.taproot.toStdString() + "\"]"));
    qmltest::Rpc(app, "sendtoaddress", qmltest::Json("{\"address\":\"" + hot.segwit.toStdString() + "\",\"amount\":5,\"fee_rate\":1}"), "hot");
    qmltest::Rpc(app, "generatetoaddress", qmltest::Json("[1,\"" + hot.taproot.toStdString() + "\"]"));
    return hot;
}
bool IsMine(BitcoinQmlApplication& app, const QString& wallet, const QString& address)
{
    return qmltest::Rpc(app, "getaddressinfo", qmltest::Json("[\"" + address.toStdString() + "\"]"), wallet).find_value("ismine").get_bool();
}
CAmount Received(BitcoinQmlApplication& app, const QString& wallet, const QString& address)
{
    return AmountFromValue(qmltest::Rpc(app, "getreceivedbyaddress", qmltest::Json("[\"" + address.toStdString() + "\",0,true]"), wallet));
}
// An active descriptor's key origin and account key, such as [fp/86h/1h/0h] and its tpub.
std::pair<QString, QString> AccountKey(const UniValue& descriptors, const QString& script)
{
    for (const auto& entry : descriptors.getValues()) {
        const auto desc = QString::fromStdString(entry.find_value("desc").get_str());
        if (!entry.find_value("active").get_bool() || entry.find_value("internal").get_bool() || !desc.startsWith(script)) continue;
        const auto match = QRegularExpression{QStringLiteral("(\\[[0-9a-f]{8}[^\\]]*\\])(tpub[A-Za-z0-9]+)")}.match(desc);
        return {match.captured(1), match.captured(2)};
    }
    return {};
}
} // namespace

class WatchOnlyIntegrationTests : public QObject
{
    Q_OBJECT
    BitcoinQmlApplication& m_app;

public:
    explicit WatchOnlyIntegrationTests(BitcoinQmlApplication& app) : m_app{app} {}

private Q_SLOTS:
    void commandLineSignerPreservesEffectiveConfiguration_data()
    {
        QTest::addColumn<bool>("conflict"); QTest::addColumn<bool>("disabled");
        QTest::newRow("cli-only") << false << false;
        QTest::newRow("cli-with-persisted-conflict") << true << false;
        QTest::newRow("explicit-disabled") << false << true;
    }
    void commandLineSignerPreservesEffectiveConfiguration()
    {
        QFETCH(bool, conflict); QFETCH(bool, disabled);
        if (conflict) qmltest::Call(m_app, &interfaces::Node::updateRwSetting, std::string{"signer"}, common::SettingsValue{std::string{"/missing/signer-persistent-override"}});
        auto* controller = qmltest::Model<WalletController>(m_app, "walletController"); QVERIFY(controller);
        controller->creation()->refreshSigners(); QTRY_VERIFY(!SignerPending(controller->creation()));
        QCOMPARE(controller->creation()->canCreateExternalSignerWallet(), !disabled);
        if (!disabled) {
            QCOMPARE(SignerName(controller->creation()), QStringLiteral("trezor_t"));
            const auto result = qmltest::Rpc(m_app, "enumeratesigners");
            QCOMPARE(result.find_value("signers").size(), size_t{1});
            QCOMPARE(result.find_value("signers")[0].find_value("fingerprint").get_str(), std::string{"00000001"});
        }
        if (conflict) QCOMPARE(qmltest::Call(m_app, &interfaces::Node::getPersistentSetting, std::string{"signer"}).get_str(), std::string{"/missing/signer-persistent-override"});
    }
    void actualSignerProcessPreservesErrorsAndRefreshesWithoutReentry()
    {
        SignerProcessFixture fixture;
        auto* controller = qmltest::Model<WalletController>(m_app, "walletController"); QVERIFY(controller);
        auto* discovery = controller->creation()->signers(); QVERIFY(discovery); QTRY_VERIFY(discovery->configurationKnown());
        discovery->editPath(fixture.command()); QVERIFY(discovery->apply());
        QTRY_VERIFY(!discovery->pending()); QVERIFY2(discovery->fresh(), qPrintable(discovery->error().message));
        const auto original = discovery->uniqueSignerId(); QVERIFY(original.endsWith(":00000001")); QCOMPARE(fixture.calls(), 1);
        for (int i{0}; i < 100; ++i) { QCOMPARE(discovery->uniqueSignerId(), original); QCOMPARE(discovery->rowCount(), 1); }
        QCOMPARE(fixture.calls(), 1);
        fixture.set(false, "00000001", "Unlock using promptpin then sendpin."); discovery->refresh();
        QTRY_VERIFY(!discovery->pending()); QVERIFY(!discovery->fresh()); QCOMPARE(discovery->rowCount(), 1);
        QVERIFY(discovery->error().message.contains("Unlock using promptpin then sendpin."));
        QVERIFY(!discovery->error().message.contains("Check that the path is correct"));
        fixture.set(false, "00000001", {}); discovery->refresh(); QTRY_VERIFY(!discovery->pending());
        QVERIFY(discovery->fresh()); QCOMPARE(discovery->uniqueSignerId(), original); QCOMPARE(fixture.calls(), 3);
        discovery->editPath("this-signer-executable-does-not-exist"); QVERIFY(discovery->apply());
        QTRY_VERIFY(!discovery->saving()); QCOMPARE(discovery->editError().code, SignerDiscoveryError::InvalidPath);
        QCOMPARE(discovery->effectivePath(), fixture.command()); QCOMPARE(fixture.calls(), 3);
        auto* legacy = qmltest::Model<SettingsModel>(m_app, "optionsModel"); QVERIFY(legacy);
        legacy->setExternalSignerPath("another-missing-signer-executable");
        QTRY_VERIFY(!legacy->settingsPending()); QVERIFY(!legacy->settingsError().isEmpty());
        QCOMPARE(legacy->externalSignerPath(), discovery->effectivePath()); QCOMPARE(fixture.calls(), 3);
    }
    void heldSignerProcessAllowsSoftwareSelectionAndConfigurationChanges()
    {
        auto* first = qmltest::CreateWallet(m_app, "first-software"); QVERIFY(first);
        auto* second = qmltest::CreateWallet(m_app, "second-software"); QVERIFY(second);
        auto* controller = qmltest::Model<WalletController>(m_app, "walletController"); QVERIFY(controller); QVERIFY(controller->selectWallet(first));
        auto* discovery = controller->creation()->signers(); QVERIFY(discovery); QTRY_VERIFY(discovery->configurationKnown());
        SignerProcessFixture fixture; fixture.set(true, "00000001", {});
        bool released{false}; const auto cleanup = qScopeGuard([&] { if (!released && QFileInfo::exists(fixture.entered)) fixture.release(); });
        discovery->editPath(fixture.command()); QVERIFY(discovery->apply());
        QTRY_VERIFY(QFileInfo::exists(fixture.entered)); QVERIFY(discovery->pending());
        auto* wallet_list = qmltest::Model<WalletListModel>(m_app, "walletListModel"); QVERIFY(wallet_list);
        wallet_list->refresh(); QTRY_VERIFY(!wallet_list->updatePending()); QVERIFY(wallet_list->fresh());
        QVERIFY(qmltest::Click(m_app, "walletBadge")); QVERIFY(qmltest::WaitForVisible(m_app, "walletSelectPopup"));
        QVERIFY(qmltest::Click(m_app, "walletSelectItem_second_software"));
        QVERIFY(qmltest::WaitForWallet(m_app, second->name()));
        QCOMPARE(controller->selectedWallet(), second); QVERIFY(second->available()); QVERIFY(discovery->pending());
        // The independent public node call completes while the signer is still
        // physically held; a busy flag cannot stand in for responsiveness.
        QCOMPARE(qmltest::Rpc(m_app, "getblockcount").getInt<int>(), 0); QVERIFY(discovery->pending());
        fixture.set(false, "00000002", {});
        discovery->editPath(fixture.command() + " --configuration-b"); QVERIFY(discovery->apply());
        QTRY_VERIFY(!discovery->saving()); QVERIFY(discovery->pending()); QCOMPARE(controller->selectedWallet(), second);
        QVERIFY(fixture.release()); released = true;
        QTRY_VERIFY(!discovery->pending()); QVERIFY2(discovery->fresh(), qPrintable(discovery->error().message));
        QVERIFY(discovery->uniqueSignerId().endsWith(":00000002")); QCOMPARE(fixture.calls(), 2);
        QCOMPARE(controller->selectedWallet(), second); QVERIFY(first->available()); QVERIFY(second->available());
    }
    void heldSignerProcessDoesNotBlockTheWalletPicker()
    {
        auto* first = qmltest::CreateWallet(m_app, "picker-first"); QVERIFY(first);
        auto* second = qmltest::CreateWallet(m_app, "picker-second"); QVERIFY(second);
        auto* controller = qmltest::Model<WalletController>(m_app, "walletController"); QVERIFY(controller); QVERIFY(controller->selectWallet(first));
        auto* options = qmltest::Model<SettingsModel>(m_app, "optionsModel"); QVERIFY(options);
        SignerProcessFixture fixture; fixture.set(true, "00000001", {});
        bool released{false}; const auto cleanup = qScopeGuard([&] { if (!released && QFileInfo::exists(fixture.entered)) fixture.release(); });
        options->setExternalSignerPath(fixture.command()); QTRY_VERIFY(!options->settingsPending()); QVERIFY(options->settingsError().isEmpty());
        controller->creation()->refreshSigners(); QTRY_VERIFY(QFileInfo::exists(fixture.entered)); QVERIFY(SignerPending(controller->creation()));
        auto* wallet_list = qmltest::Model<WalletListModel>(m_app, "walletListModel"); QVERIFY(wallet_list);
        wallet_list->refresh(); QTRY_VERIFY(!wallet_list->updatePending()); QVERIFY(wallet_list->fresh());
        QVERIFY(qmltest::Click(m_app, "walletBadge")); QVERIFY(qmltest::WaitForVisible(m_app, "walletSelectPopup"));
        QVERIFY(qmltest::Click(m_app, "walletSelectItem_picker_second")); QVERIFY(qmltest::WaitForWallet(m_app, second->name()));
        QCOMPARE(controller->selectedWallet(), second); QVERIFY(SignerPending(controller->creation()));
        fixture.set(false, "00000001", {}); QVERIFY(fixture.release()); released = true;
        QTRY_VERIFY(!SignerPending(controller->creation())); QVERIFY(controller->creation()->canCreateExternalSignerWallet());
        QCOMPARE(controller->selectedWallet(), second);
    }
    void signerDescriptorOperationDoesNotRetargetAcrossChanges_data()
    {
        QTest::addColumn<int>("scenario");
        QTest::newRow("fresh-creation-chooses-current-sole-origin") << 0;
        QTest::newRow("compatible-replacement-during-descriptors") << 1;
        QTest::newRow("incompatible-origin-during-descriptors") << 2;
        QTest::newRow("discovery-after-descriptor-binding") << 3;
    }
    void signerDescriptorOperationDoesNotRetargetAcrossChanges()
    {
        QFETCH(int, scenario);
        auto* keys_a = qmltest::CreateWallet(m_app, "keys-a"); QVERIFY(keys_a);
        auto* keys_b = qmltest::CreateWallet(m_app, "keys-b"); QVERIFY(keys_b);
        const auto family_a = ReadDescriptorFamily(m_app, keys_a->name()), family_b = ReadDescriptorFamily(m_app, keys_b->name());
        QVERIFY(family_a.strings != family_b.strings);
        QVERIFY2(family_a.fingerprint != family_b.fingerprint, "This fixture needs two distinct protocol hints; fingerprints are not assumed unique wallet/device identifiers.");
        auto* controller = qmltest::Model<WalletController>(m_app, "walletController"); QVERIFY(controller);
        auto* discovery = controller->creation()->signers(); QVERIFY(discovery); QTRY_VERIFY(discovery->configurationKnown());
        SignerProcessFixture fixture; fixture.receive = family_a.receive; fixture.internal = family_a.internal;
        fixture.set(false, family_a.fingerprint, {}, scenario == 1 || scenario == 2);
        bool released{false}; const auto cleanup = qScopeGuard([&] { if (!released && QFileInfo::exists(fixture.entered)) fixture.release(); });
        discovery->editPath(fixture.command()); QVERIFY(discovery->apply()); QTRY_VERIFY(!discovery->pending());
        QVERIFY(discovery->fresh()); QVERIFY(discovery->uniqueSignerId().endsWith(QLatin1Char(':') + family_a.fingerprint));
        if (scenario == 0) { fixture.receive = family_b.receive; fixture.internal = family_b.internal; fixture.set(false, family_b.fingerprint, {}); }
        // This native caller owns the factory result. No JavaScript wrapper
        // exists here to collect a JavaScript-owned editor after the flow.
        const std::unique_ptr<WalletCreationModel> editor{controller->creation()->newCreation()};
        QVERIFY(editor); editor->chooseKind(WalletCreationModel::ExternalSigner); editor->name()->edit("bound-operation");
        QTRY_VERIFY(editor->canCreate()); auto* operation = editor->create({}, {}); QVERIFY(operation); QVERIFY(operation->accepted());
        if (scenario == 1 || scenario == 2) {
            QTRY_VERIFY(QFileInfo::exists(fixture.entered));
            QFile entered{fixture.entered}; QVERIFY(entered.open(QIODevice::ReadOnly)); const auto captured = QJsonDocument::fromJson(entered.readAll()).object();
            QCOMPARE(captured.value("command").toString(), QStringLiteral("getdescriptors")); QCOMPARE(captured.value("requested").toString(), family_a.fingerprint);
            if (scenario == 2) { fixture.receive = family_b.receive; fixture.internal = family_b.internal; }
            fixture.set(false, scenario == 1 ? family_a.fingerprint : family_b.fingerprint, {});
            QVERIFY(fixture.release()); released = true;
        }
        QTRY_VERIFY(operation->terminal());
        if (scenario == 2) {
            QVERIFY(!operation->resultWallet()); QVERIFY(!operation->canOpenResult()); QVERIFY(!controller->walletForName("bound-operation"));
            QVERIFY(!operation->error().message.isEmpty());
            const auto wallet_dir = qmltest::Call(m_app, [](interfaces::Node* node) { return node->walletLoader().getWalletDir(); });
            const bool artifact = QFileInfo::exists(QDir(QString::fromStdString(wallet_dir)).filePath("bound-operation"));
            // Core throws after beginning creation. A test's independent
            // directory observation cannot turn that receipt into a known
            // successful/failed effect or authorize an automatic replay.
            QVERIFY(artifact); QCOMPARE(operation->phase(), WalletLifecycleOperation::Uncertain);
            QCOMPARE(operation->result().effect, WalletLifecycleOperationResult::PossibleEffect); QVERIFY(!operation->outcomeKnown());
            QVERIFY(!operation->canRetry()); QVERIFY(operation->error().message.contains("may not have"));
            QVERIFY(operation->error().message.contains("wallet directory"));
            const auto loaded = qmltest::Rpc(m_app, "listwallets");
            for (const auto& name : loaded.getValues()) QVERIFY(name.get_str() != "bound-operation");
        } else {
            QCOMPARE(operation->phase(), WalletLifecycleOperation::Succeeded); auto* created = operation->resultWallet(); QVERIFY(created); QVERIFY(operation->canOpenResult());
            const auto expected = scenario == 0 ? family_b.strings : family_a.strings;
            QCOMPARE(ReadDescriptorFamily(m_app, created->name()).strings, expected);
            if (scenario == 3) {
                auto* selected = controller->selectedWallet(); const auto result_id = operation->result().result_id;
                fixture.receive = family_b.receive; fixture.internal = family_b.internal; fixture.set(false, family_b.fingerprint, {});
                discovery->refresh(); QTRY_VERIFY(!discovery->pending()); QVERIFY(discovery->fresh());
                QVERIFY(discovery->uniqueSignerId().endsWith(QLatin1Char(':') + family_b.fingerprint));
                QCOMPARE(ReadDescriptorFamily(m_app, created->name()).strings, family_a.strings);
                QCOMPARE(operation->resultWallet(), created); QCOMPARE(operation->result().result_id, result_id); QCOMPARE(controller->selectedWallet(), selected);
            }
        }
        QCOMPARE(qmltest::Rpc(m_app, "getrawmempool").size(), size_t{0});
    }

    void createFromXpubAndPrepareUnsignedTransaction()
    {
        auto* source = qmltest::CreateWallet(m_app, "source");
        QVERIFY(source);
        const auto descriptors = qmltest::Rpc(m_app, "listdescriptors", {}, source->name());
        QString xpub;
        for (const auto& entry : descriptors.find_value("descriptors").getValues()) {
            const auto descriptor = QString::fromStdString(entry.find_value("desc").get_str());
            if (!descriptor.startsWith("wpkh(") || entry.find_value("internal").get_bool()) continue;
            xpub = QRegularExpression{QStringLiteral("([tx]pub[A-Za-z0-9]+)")}.match(descriptor).captured(1);
            break;
        }
        QVERIFY(!xpub.isEmpty());
        QVERIFY(qmltest::Click(m_app, "walletBadge"));
        QVERIFY(qmltest::Click(m_app, "walletSelectAddWalletButton"));
        QVERIFY(qmltest::Click(m_app, "walletTypeViewOnly"));
        QVERIFY(qmltest::SetText(m_app, "createWalletNameInput", "watchonly"));
        QVERIFY(qmltest::SetText(m_app, "watchOnlyXpubInput", xpub));
        // A bare key does not say its address type or when it was created.
        QVERIFY(qmltest::WaitForVisible(m_app, "watchOnlyAddressType"));
        QVERIFY(qmltest::Click(m_app, "watchOnlyBirth_unknown"));
        QVERIFY(!qmltest::Find(m_app, "createWalletFormCreateButton")->property("enabled").toBool());
        QVERIFY(qmltest::Click(m_app, "watchOnlyAddressType_bech32"));
        QVERIFY(qmltest::Click(m_app, "createWalletFormCreateButton"));
        QVERIFY(qmltest::WaitForVisible(m_app, "walletCreationReadyPage"));
        QVERIFY(qmltest::Click(m_app, "createWalletReadyDoneButton"));
        auto* wallet = qmltest::WaitForWallet(m_app, "watchonly");
        QVERIFY(wallet);
        QCOMPARE(wallet->keySchemeKind(), WalletModel::KeyScheme::WatchOnly);
        QVERIFY(!wallet->canManagePassphrase());
        QVERIFY(!qmltest::Rpc(m_app, "getwalletinfo", {}, wallet->name()).find_value("private_keys_enabled").get_bool());
        // Keep one mature input and one immature reward without 99 unused rewards.
        const auto mining_address = qmltest::NewAddress(m_app, wallet->name());
        qmltest::Rpc(m_app, "generatetoaddress", qmltest::Json("[2,\"" + mining_address.toStdString() + "\"]"));
        qmltest::Rpc(m_app, "generatetodescriptor", qmltest::Json("[99,\"raw(6a)\"]"));
        QTRY_COMPARE(wallet->balanceSatoshi(), 50 * COIN);
        QCOMPARE(AmountFromValue(qmltest::Rpc(m_app, "getbalances", {}, wallet->name()).find_value("mine").find_value("immature")), 50 * COIN);
        QCOMPARE(qmltest::Rpc(m_app, "listunspent", {}, wallet->name()).size(), 1U);
        QVERIFY(qmltest::Click(m_app, "sendTabButton"));
        QVERIFY(qmltest::SetText(m_app, "sendAddressInput", qmltest::NewAddress(m_app, source->name())));
        QVERIFY(qmltest::SetText(m_app, "sendAmountInput", "1"));
        wallet->setCustomFeeEnabled(true);
        wallet->setCustomFeeRate("2");
        auto* review = qmltest::FindVisible(m_app, "sendReviewButton");
        QVERIFY(review);
        // macOS buttons normally keep text focus; exercise the Linux focus
        // handoff too, without pre-blurring the amount or bypassing the click.
        QVERIFY(review->setProperty("focusPolicy", Qt::StrongFocus));
        QSignalSpy reviewed{review, SIGNAL(clicked())};
        QVERIFY(qmltest::Click(m_app, "sendReviewButton"));
        QCOMPARE(reviewed.count(), 1);
        QVERIFY(qmltest::WaitForVisible(m_app, "sendTransactionReviewPage"));
        auto* review_popup = qmltest::Find(m_app, "transactionReviewPopup");
        auto* send_button = qmltest::Find(m_app, "sendTransactionReviewSendButton");
        auto* save_button = qmltest::FindVisible(m_app, "sendTransactionReviewSaveButton");
        QVERIFY(review_popup && send_button && save_button);
        QTRY_VERIFY(review_popup->property("opened").toBool());
        QVERIFY(!send_button->property("visible").toBool());
        QVERIFY(save_button->property("visible").toBool());
        QVERIFY(wallet->currentTransaction());
        QVERIFY(!wallet->currentTransactionCanSend());
        QVERIFY(!wallet->currentTransactionCanBroadcast());
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto path = directory.filePath("watchonly.psbt");
        auto* save_path = qmltest::Find(m_app, "sendTransactionReviewSavePsbtPathField");
        QVERIFY(save_path && save_path->setProperty("text", path));
        QVERIFY(qmltest::Click(m_app, "sendTransactionReviewSaveButton"));
        QTRY_VERIFY(QFileInfo{path}.size() > 0);
        // The file can land before the save outcome is published; wait for it.
        QTRY_COMPARE(wallet->psbtActionState(), WalletModel::PsbtActionState::PsbtSaved);
        QCOMPARE(wallet->psbtSavedPath(), path);
        QVERIFY(!AwaitCommittedSend(*wallet));
        const auto broadcast = wallet->requestBroadcastCurrentTransaction();
        QVERIFY(AwaitPsbtAction(*wallet, broadcast));
        QCOMPARE(wallet->psbtActionState(), WalletModel::PsbtActionState::PsbtFailed);
        QCOMPARE(qmltest::Rpc(m_app, "getrawmempool").size(), 0U);
        PartiallySignedTransaction psbt{CMutableTransaction{}, /*version=*/2};
        QCOMPARE(PsbtQmlModel::LoadPsbtFromFile(path, psbt), QString{});
        QVERIFY(!psbt.inputs.empty());
        for (const auto& input : psbt.inputs) QVERIFY(input.partial_sigs.empty());
        const auto exported = psbt.GetUnsignedTx();
        QVERIFY(exported);
        const CMutableTransaction reviewed_tx{*wallet->currentTransaction()->getWtx()};
        // The real Core producer and export preserve the commitment consumed by
        // signer approval. Actual hostile-return wiring is exercised by the
        // two external-signer subprocess scenarios in stage 8.
        QVERIFY(MatchesUnsignedTransaction(reviewed_tx, *exported));
        QCOMPARE(exported->GetHash(), reviewed_tx.GetHash());
    }

    // #737: Core writes the blank wallet before the descriptors are imported.
    // A failed import must report the wallet it left on disk, not "no wallet",
    // and must not let the user repeat creation over it.
    void failedXpubImportReportsTheBlankWalletLeftOnDisk()
    {
        auto* source = qmltest::CreateWallet(m_app, "xpub-source"); QVERIFY(source);
        const auto xpub = ReceiveXpub(m_app, source->name()); QVERIFY(!xpub.isEmpty());
        auto* controller = qmltest::Model<WalletController>(m_app, "walletController"); QVERIFY(controller);
        const QDir wallet_dir{QString::fromStdString(qmltest::Call(m_app, [](interfaces::Node* node) { return node->walletLoader().getWalletDir(); }))};
        const QString name{QStringLiteral("xpub-import-fails")};
        const auto path = wallet_dir.filePath(name);
        QVERIFY(!QFileInfo::exists(path));

        // A key at the maximum BIP32 depth decodes, but Core cannot derive
        // /0/* from it. The form refuses it before any wallet file exists.
        auto key = DecodeExtPubKey(xpub.toStdString()); QVERIFY(key.pubkey.IsValid());
        key.nDepth = std::numeric_limits<unsigned char>::max();
        CExtPubKey child; QVERIFY(!key.Derive(child, 0));
        const auto underivable = QString::fromStdString(EncodeExtPubKey(key));
        const std::unique_ptr<WalletCreationModel> refused{controller->creation()->newCreation()}; QVERIFY(refused);
        refused->chooseKind(WalletCreationModel::WatchOnly);
        refused->name()->edit(name); refused->extendedPublicKey()->edit(underivable);
        QTRY_VERIFY(refused->needsAddressType()); refused->chooseAddressType("bech32");
        QTRY_VERIFY(!refused->extendedPublicKey()->error().isEmpty()); QVERIFY(!refused->canCreate());

        // The form refuses what Core's importer would, so Core is made to fail
        // where the form cannot see it: the node prunes the blocks a rescan
        // from the descriptor's date needs, and the form's history check is
        // left unset. The real importDescriptors call then fails after
        // createWallet has succeeded.
        const auto address = qmltest::NewAddress(m_app, source->name());
        const auto generate = [&](int blocks) { qmltest::Rpc(m_app, "generatetoaddress", qmltest::Json("[" + std::to_string(blocks) + ",\"" + address.toStdString() + "\"]")); };
        generate(700);
        QVERIFY(qmltest::Rpc(m_app, "pruneblockchain", qmltest::Json("[300]")).getInt<int>() > 0);
        controller->creation()->setHistoryStart({});
        const auto descriptor = "wpkh(" + xpub.toStdString() + "/0/*)";
        const auto dated = QString::fromStdString("[{\"desc\":\"" + descriptor + "\",\"timestamp\":0,\"active\":true}]");
        const std::unique_ptr<WalletCreationModel> editor{controller->creation()->newCreation()}; QVERIFY(editor);
        editor->chooseKind(WalletCreationModel::WatchOnly);
        editor->name()->edit(name); editor->extendedPublicKey()->edit(dated);
        QTRY_VERIFY(editor->canCreate());
        auto* operation = editor->create({}, {}); QVERIFY(operation); QVERIFY(operation->accepted());
        QTRY_VERIFY_WITH_TIMEOUT(operation->terminal(), 30'000);

        // The report: storage was created, setup did not finish, do not retry.
        QCOMPARE(operation->phase(), WalletLifecycleOperation::Partial);
        QVERIFY(operation->outcomeKnown());
        QCOMPARE(operation->result().effect, WalletLifecycleOperationResult::SetupIncomplete);
        QCOMPARE(operation->error().code, QStringLiteral("SetupIncomplete"));
        QVERIFY2(operation->error().message.contains("Rescan failed for descriptor"), qPrintable(operation->error().message));
        QVERIFY(!operation->error().recovery.isEmpty());
        QCOMPARE(operation->result().recovery_paths.size(), 1);
        QCOMPARE(QFileInfo{operation->result().recovery_paths.front()}.canonicalFilePath(), QFileInfo{path}.canonicalFilePath());
        QVERIFY(!operation->resultWallet()); QVERIFY(!operation->canOpenResult()); QVERIFY(!operation->canRetry());
        QVERIFY(!controller->walletForName(name));

        // The disk agrees with the report: the wallet exists, is listed, is not
        // loaded, and holds the descriptor Core added before its rescan failed.
        QVERIFY(QFileInfo::exists(path));
        QVERIFY(Contains(qmltest::Rpc(m_app, "listwalletdir").find_value("wallets"), name.toStdString()));
        QVERIFY(!Contains(qmltest::Rpc(m_app, "listwallets"), name.toStdString()));
        qmltest::Rpc(m_app, "loadwallet", qmltest::Json("[\"" + name.toStdString() + "\"]"));
        QCOMPARE(qmltest::Rpc(m_app, "listdescriptors", {}, name).find_value("descriptors").size(), size_t{1});
        QVERIFY(!qmltest::Rpc(m_app, "getwalletinfo", {}, name).find_value("private_keys_enabled").get_bool());
        qmltest::Rpc(m_app, "unloadwallet", qmltest::Json("[\"" + name.toStdString() + "\"]"));

        // Creating again under that name is refused before Core is called.
        const std::unique_ptr<WalletCreationModel> again{controller->creation()->newCreation()}; QVERIFY(again);
        again->chooseKind(WalletCreationModel::WatchOnly);
        again->name()->edit(name); again->extendedPublicKey()->edit(xpub);
        QTRY_VERIFY(!again->name()->error().isEmpty());
        QVERIFY(!again->canCreate());
    }

    // #1144: listdescriptors output keeps the creation times, so the rescan finds earlier payments.
    void listDescriptorsOutputRestoresHistory()
    {
        FundHotWallet(m_app);
        const auto listed = qmltest::Rpc(m_app, "listdescriptors", {}, "hot");
        QVERIFY(CreateViewOnly(m_app, "watch-json", QString::fromStdString(listed.write())));
        QVERIFY(!qmltest::Rpc(m_app, "getwalletinfo", {}, "watch-json").find_value("private_keys_enabled").get_bool());
        const auto original = qmltest::Rpc(m_app, "getbalances", {}, "hot").find_value("mine");
        QVERIFY(AmountFromValue(original.find_value("trusted")) > 0); QVERIFY(AmountFromValue(original.find_value("immature")) > 0);
        QCOMPARE(qmltest::Rpc(m_app, "getbalances", {}, "watch-json").find_value("mine").write(), original.write());
        // Descriptors carry no address book, so compare coins and known transactions, not listed entries.
        const auto coins = [&](const QString& wallet) {
            QStringList result;
            const auto unspent = qmltest::Rpc(m_app, "listunspent", qmltest::Json("[0]"), wallet);
            for (const auto& utxo : unspent.getValues())
                result << QStringLiteral("%1:%2:%3").arg(QString::fromStdString(utxo.find_value("txid").get_str())).arg(utxo.find_value("vout").getInt<int>()).arg(AmountFromValue(utxo.find_value("amount")));
            result.sort(); return result;
        };
        QCOMPARE(coins("watch-json"), coins("hot"));
        const auto transactions = qmltest::Rpc(m_app, "listtransactions", qmltest::Json("[\"*\",1000]"), "hot");
        for (const auto& tx : transactions.getValues())
            qmltest::Rpc(m_app, "gettransaction", qmltest::Json("[\"" + tx.find_value("txid").get_str() + "\"]"), "watch-json");
        QCOMPARE(qmltest::Rpc(m_app, "getnewaddress", qmltest::Json("[\"\",\"bech32m\"]"), "watch-json").get_str(),
                 qmltest::Rpc(m_app, "getnewaddress", qmltest::Json("[\"\",\"bech32m\"]"), "hot").get_str());
        QCOMPARE(qmltest::Rpc(m_app, "getrawchangeaddress", qmltest::Json("[\"bech32\"]"), "watch-json").get_str(),
                 qmltest::Rpc(m_app, "getrawchangeaddress", qmltest::Json("[\"bech32\"]"), "hot").get_str());
    }

    // #1144: Taproot descriptors pasted as lines watch Taproot addresses, scanned from the chosen date.
    void descriptorLinesKeepTheirAddressType()
    {
        const auto hot = FundHotWallet(m_app);
        QStringList lines;
        const auto listed = qmltest::Rpc(m_app, "listdescriptors", {}, "hot");
        for (const auto& entry : listed.find_value("descriptors").getValues()) {
            const auto desc = QString::fromStdString(entry.find_value("desc").get_str());
            if (entry.find_value("active").get_bool() && desc.startsWith("tr(")) lines << desc;
        }
        QCOMPARE(lines.size(), 2);
        QVERIFY(CreateViewOnly(m_app, "watch-taproot", lines.join('\n'), "watchOnlyBirth_unknown"));
        QVERIFY(IsMine(m_app, "watch-taproot", hot.taproot)); QVERIFY(!IsMine(m_app, "watch-taproot", hot.segwit));
        QVERIFY(Received(m_app, "hot", hot.taproot) > 0); QCOMPARE(Received(m_app, "watch-taproot", hot.taproot), Received(m_app, "hot", hot.taproot));
    }

    // #1144: a Taproot account key with its origin, and a vpub, watch the addresses their wallet used.
    void extendedKeysKeepTheirAddressType()
    {
        const auto hot = FundHotWallet(m_app);
        const auto descriptors = qmltest::Rpc(m_app, "listdescriptors", {}, "hot").find_value("descriptors");
        const auto [origin, taproot_key] = AccountKey(descriptors, "tr(");
        QVERIFY(!origin.isEmpty() && !taproot_key.isEmpty());
        QVERIFY(CreateViewOnly(m_app, "watch-taproot-key", origin + taproot_key, "watchOnlyBirth_unknown"));
        QVERIFY(IsMine(m_app, "watch-taproot-key", hot.taproot));
        QVERIFY(Received(m_app, "hot", hot.taproot) > 0); QCOMPARE(Received(m_app, "watch-taproot-key", hot.taproot), Received(m_app, "hot", hot.taproot));
        // The same SegWit account key as a vpub, whose version names its type.
        const auto key = DecodeExtPubKey(AccountKey(descriptors, "wpkh(").second.toStdString()); QVERIFY(key.pubkey.IsValid());
        std::vector<unsigned char> data;
        QVERIFY(DecodeBase58Check(EncodeExtPubKey(key), data, BIP32_EXTKEY_WITH_VERSION_SIZE));
        std::ranges::copy(std::array<unsigned char, 4>{0x04, 0x5f, 0x1c, 0xf6}, data.begin());
        QVERIFY(CreateViewOnly(m_app, "watch-vpub", QString::fromStdString(EncodeBase58Check(data)), "watchOnlyBirth_unknown"));
        QVERIFY(IsMine(m_app, "watch-vpub", hot.segwit)); QCOMPARE(Received(m_app, "watch-vpub", hot.segwit), 5 * COIN);
    }

    // #1057: the Descriptors pages show the wallet's own descriptors, and
    // "Copy all for Bitcoin Core" imports through #1144 as the same wallet.
    void descriptorExportsRoundTripThroughTheImportForm()
    {
        FundHotWallet(m_app);
        auto* hot = qmltest::WaitForWallet(m_app, "hot"); QVERIFY(hot);
        auto* backups = hot->backups(); QVERIFY(backups);
        QTRY_VERIFY(backups->canShowDescriptors());
        const auto exports = backups->descriptorExports();
        QCOMPARE(exports.size(), qsizetype{4});
        const auto row = [&](const QString& id) {
            for (const auto& item : exports) if (item.toMap().value("id").toString() == id) return item.toMap();
            return QVariantMap{};
        };
        const auto segwit = row("bech32"), taproot = row("bech32m");
        QVERIFY(segwit.value("descriptor").toString().startsWith("wpkh(")); QVERIFY(segwit.value("descriptor").toString().contains("/<0;1>/*"));
        QVERIFY(segwit.value("extendedKey").toString().startsWith("vpub")); QVERIFY(taproot.value("extendedKey").toString().startsWith("tpub"));
        // The key is the one listdescriptors names for the active receive chain.
        const auto listed = qmltest::Rpc(m_app, "listdescriptors", {}, "hot").find_value("descriptors");
        QCOMPARE(AccountKey(listed, "wpkh(").second, segwit.value("xpub").toString());
        QVERIFY(backups->descriptorImportOmittedCount() == 0);
        // The copied JSON keeps each creation time, so the import finds the history.
        QVERIFY(CreateViewOnly(m_app, "watch-copy", backups->descriptorImportJson()));
        QCOMPARE(qmltest::Rpc(m_app, "getbalances", {}, "watch-copy").find_value("mine").write(),
                 qmltest::Rpc(m_app, "getbalances", {}, "hot").find_value("mine").write());
        for (const auto& [method, params] : {std::pair{"getnewaddress", "[\"\",\"bech32m\"]"}, std::pair{"getnewaddress", "[\"\",\"bech32\"]"},
                                             std::pair{"getrawchangeaddress", "[\"bech32\"]"}}) {
            QCOMPARE(qmltest::Rpc(m_app, method, qmltest::Json(params), "watch-copy").get_str(), qmltest::Rpc(m_app, method, qmltest::Json(params), "hot").get_str());
        }
    }

    // #1057: a watch-only copy saved through the wallet's backups restores
    // as the same wallet without private keys, and offers no copy of itself.
    void watchOnlyCopyRestoresWithoutPrivateKeys()
    {
        FundHotWallet(m_app);
        auto* hot = qmltest::WaitForWallet(m_app, "hot"); QVERIFY(hot);
        QTRY_VERIFY(hot->backups()->canExportWatchOnly());
        QTemporaryDir directory; QVERIFY(directory.isValid());
        const auto path = directory.filePath("hot-watchonly.dat");
        QString why;
        const std::unique_ptr<FileSaveOperation> operation{hot->backups()->startBackup(path, why, WalletBackupInterface::WatchOnly)};
        QVERIFY2(operation, qPrintable(why));
        QTRY_VERIFY_WITH_TIMEOUT(!operation->busy() || operation->confirmationRequired(), 30'000);
        if (operation->confirmationRequired()) QVERIFY(operation->confirm());
        QTRY_VERIFY_WITH_TIMEOUT(!operation->busy(), 30'000);
        QVERIFY2(operation->saved(), qPrintable(operation->error()));
        QCOMPARE(QFileInfo{operation->finalPath()}.canonicalFilePath(), QFileInfo{path}.canonicalFilePath());
        qmltest::Rpc(m_app, "restorewallet", qmltest::Json("[\"watch-restored\",\"" + path.toStdString() + "\"]"));
        auto* restored = qmltest::SelectOpenWalletForSetup(m_app, "watch-restored"); QVERIFY(restored);
        QVERIFY(!qmltest::Rpc(m_app, "getwalletinfo", {}, "watch-restored").find_value("private_keys_enabled").get_bool());
        QCOMPARE(qmltest::Rpc(m_app, "getbalances", {}, "watch-restored").find_value("mine").write(),
                 qmltest::Rpc(m_app, "getbalances", {}, "hot").find_value("mine").write());
        QCOMPARE(qmltest::Rpc(m_app, "getnewaddress", qmltest::Json("[\"\",\"bech32m\"]"), "watch-restored").get_str(),
                 qmltest::Rpc(m_app, "getnewaddress", qmltest::Json("[\"\",\"bech32m\"]"), "hot").get_str());
        // A wallet without private keys is already watch-only.
        QTRY_VERIFY(restored->available());
        QVERIFY(QTest::qWaitFor([&] { return !restored->backups()->canExportWatchOnly() && restored->backups()->canShowDescriptors(); }, 10'000));
        QVERIFY(!restored->backups()->startBackup(directory.filePath("again.dat"), why, WalletBackupInterface::WatchOnly));
        QVERIFY(why.contains("already watch-only"));
    }

    // #1144: a date before the pruned blocks is refused or not offered before the wallet file exists, so a later date can reuse the name.
    void prunedBlocksAreCheckedBeforeCreating()
    {
        QVERIFY(qmltest::CreateWallet(m_app, "hot"));
        const auto address = qmltest::NewAddress(m_app, "hot");
        const auto generate = [&](int blocks) { qmltest::Rpc(m_app, "generatetoaddress", qmltest::Json("[" + std::to_string(blocks) + ",\"" + address.toStdString() + "\"]")); };
        qmltest::Rpc(m_app, "setmocktime", qmltest::Json("[" + std::to_string(QDateTime::currentSecsSinceEpoch() - 400 * 24 * 60 * 60) + "]"));
        generate(700);
        qmltest::Rpc(m_app, "setmocktime", qmltest::Json("[0]"));
        generate(400);
        QVERIFY(qmltest::Rpc(m_app, "pruneblockchain", qmltest::Json("[600]")).getInt<int>() > 0);
        const auto listed = qmltest::Rpc(m_app, "listdescriptors", {}, "hot").find_value("descriptors");
        QStringList lines; UniValue dated{UniValue::VARR}, mixed{UniValue::VARR};
        for (const auto& entry : listed.getValues()) {
            const auto desc = entry.find_value("desc").get_str();
            // Keep every listed field, as pasted listdescriptors output would.
            UniValue with_time{entry}; with_time.pushKV("timestamp", 0);
            UniValue without_time{UniValue::VOBJ};
            for (size_t i = 0; i < entry.size(); ++i) if (entry.getKeys()[i] != "timestamp") without_time.pushKV(entry.getKeys()[i], entry.getValues()[i]);
            dated.push_back(with_time);
            mixed.push_back(desc.starts_with("wpkh(") ? with_time : without_time);
            if (entry.find_value("active").get_bool() && desc.starts_with("wpkh(")) lines << QString::fromStdString(desc);
        }
        const auto error = [&] { auto* text = qmltest::Find(m_app, "createWalletFormErrorText"); return text ? text->property("text").toString() : QString{}; };
        const auto attempt = [&](const QString& text, const char* birth) {
            if (!qmltest::SetText(m_app, "watchOnlyXpubInput", text)) return false;
            if (birth && !qmltest::Click(m_app, birth)) return false;
            if (!QTest::qWaitFor([&] { auto* button = qmltest::Find(m_app, "createWalletFormCreateButton"); return button && button->property("enabled").toBool(); }, 10'000)) return false;
            if (!birth && qmltest::Find(m_app, "watchOnlyBirthDate")->property("visible").toBool()) return false;
            return qmltest::Click(m_app, "createWalletFormCreateButton");
        };
        QVERIFY(qmltest::Click(m_app, "walletBadge")); QVERIFY(qmltest::Click(m_app, "walletSelectAddWalletButton")); QVERIFY(qmltest::Click(m_app, "walletTypeViewOnly"));
        QVERIFY(qmltest::SetText(m_app, "createWalletNameInput", "watch-pruned"));
        // Dated descriptors before the pruned blocks are refused without asking for a date.
        QVERIFY(attempt(QString::fromStdString(dated.write()), nullptr));
        QTRY_VERIFY_WITH_TIMEOUT(error().contains("Import them on a node that has all blocks"), 15'000);
        QVERIFY(!Contains(qmltest::Rpc(m_app, "listwalletdir").find_value("wallets"), "watch-pruned"));
        // Only dates the node has blocks for are offered, with its oldest block among them.
        QVERIFY(qmltest::SetText(m_app, "watchOnlyXpubInput", lines.join('\n')));
        QTRY_VERIFY_WITH_TIMEOUT([&] { auto* kept = qmltest::Find(m_app, "watchOnlyBirth_kept"); return kept && kept->property("enabled").toBool(); }(), 10'000);
        QVERIFY(qmltest::Find(m_app, "watchOnlyBirth_kept")->property("text").toString().startsWith("Since "));
        QVERIFY(!qmltest::Find(m_app, "watchOnlyBirth_unknown")->property("enabled").toBool());
        QVERIFY(qmltest::Find(m_app, "watchOnlyBirth_month")->property("enabled").toBool());
        // A later date does not help a dated descriptor that needs the pruned blocks.
        QVERIFY(attempt(QString::fromStdString(mixed.write()), "watchOnlyBirth_month"));
        QTRY_VERIFY_WITH_TIMEOUT(error().contains("Import them on a node that has all blocks") && !error().contains("Choose a later date"), 15'000);
        // A later date reuses the name.
        QVERIFY(attempt(lines.join('\n'), "watchOnlyBirth_month"));
        // The import rescans about 400 blocks with a wallet transaction in each,
        // which takes longer than WaitForVisible allows on a loaded machine.
        QTRY_VERIFY_WITH_TIMEOUT([&] { auto* page = qmltest::Find(m_app, "walletCreationReadyPage"); return page && page->property("visible").toBool(); }(), 120'000);
        QVERIFY(qmltest::WaitForVisible(m_app, "walletCreationReadyPage"));
        QVERIFY(!qmltest::Rpc(m_app, "getwalletinfo", {}, "watch-pruned").find_value("private_keys_enabled").get_bool());
    }

    void invalidXpubDoesNotCreateWallet()
    {
        auto* controller = qmltest::Model<WalletController>(m_app, "walletController");
        QVERIFY(controller);
        OutcomeSpy created{controller->creation(), OutcomeSpy::Kind::Created};

        // Exercise the watch-only creation form's inline xpub validation first.
        QVERIFY(qmltest::Click(m_app, "walletBadge"));
        QVERIFY(qmltest::WaitForVisible(m_app, "walletCreationTypePage"));
        QVERIFY(qmltest::Click(m_app, "walletTypeViewOnly"));
        QVERIFY(qmltest::WaitForVisible(m_app, "createWalletFormPage"));
        QVERIFY(qmltest::SetText(m_app, "createWalletNameInput", "invalid"));
        QVERIFY(qmltest::SetText(m_app, "watchOnlyXpubInput", "not an extended public key"));
        auto* xpub_entry = qmltest::FindVisible(m_app, "createWalletXpubEntry");
        QVERIFY(xpub_entry);
        QTRY_COMPARE(xpub_entry->property("errorText").toString(), QStringLiteral("Enter descriptors, or an extended public key (xpub)."));
        auto* create_button = qmltest::FindVisible(m_app, "createWalletFormCreateButton");
        QVERIFY(create_button);
        QVERIFY(!create_button->property("enabled").toBool());

        // Bypassing the UI guard must also fail cleanly.
        const QPointer<WalletLifecycleOperation> operation{controller->creation()->create(WalletCreationModel::WatchOnly, "invalid", "not an extended public key")}; QVERIFY(operation);
        QTRY_VERIFY(operation->terminal()); QVERIFY(!operation->errorText().isEmpty());
        QTRY_VERIFY(!controller->walletLoadInProgress());
        QCOMPARE(created.count(), 0);
        QCOMPARE(qmltest::Rpc(m_app, "listwallets").size(), 0U);
        QVERIFY(!AwaitWalletPathCheck(*controller, "invalid"));
    }
};

std::unique_ptr<QObject> CreateWatchOnlyTests(BitcoinQmlApplication& app, WalletMode)
{
    return std::make_unique<WatchOnlyIntegrationTests>(app);
}

QStringList WatchOnlyTestArguments(const QString& selector)
{
    if (selector.startsWith(QStringLiteral("prunedBlocksAreCheckedBeforeCreating")) ||
        selector.startsWith(QStringLiteral("failedXpubImportReportsTheBlankWalletLeftOnDisk"))) {
        return {QStringLiteral("-prune=1"), QStringLiteral("-fastprune")};
    }
    if (!selector.startsWith(QStringLiteral("commandLineSignerPreservesEffectiveConfiguration"))) return {};
    if (selector.contains(QStringLiteral("explicit-disabled"))) return {QStringLiteral("-signer=")};
    const auto mock = QStringLiteral(BITCOINQML_SIGNER_MOCK_SOURCE);
    const auto python = QStandardPaths::findExecutable(QStringLiteral("python3"));
    if (python.isEmpty() || !QFileInfo::exists(mock)) throw std::runtime_error("Pinned Core signer fixture/Python unavailable");
    return {QStringLiteral("-signer=") + python + QLatin1Char(' ') + QFileInfo(mock).absoluteFilePath()};
}

#include <test_watchonly.moc>
