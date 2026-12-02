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
#include <qml/models/psbtfee.h>
#include <qml/models/psbtqmlmodel.h>
#include <qml/models/signertransaction.h>
#include <qml/models/settingsmodel.h>
#include <qml/retainedvalue.h>
#include <qml/walletbump.h>
#include <qml/walletsend.h>
#include <qml/walletsigning.h>
#include <core_io.h>
#include <key_io.h>
#include <pubkey.h>
#include <rpc/util.h>
#include <streams.h>
#include <util/strencodings.h>

#include <QRegularExpression>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QFileInfo>
#include <QDir>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QStandardPaths>
#include <QTcpSocket>
#include <QScopeGuard>

#include <array>
#include <atomic>
#include <limits>
#include <map>
#include <mutex>
#include <tuple>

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
        const QByteArray source{R"py(import base64
import json
from pathlib import Path
import socket
import sys

state = json.loads(Path(sys.argv[1]).read_text())
cli_args = sys.argv[2:]
stdin_args = sys.stdin.read().split() if "--stdin" in cli_args else []
args = [*cli_args, *stdin_args]
command = "signtx" if "signtx" in args else "getdescriptors" if "getdescriptors" in args else "enumerate" if "enumerate" in args else "unknown"
requested = args[args.index("--fingerprint") + 1] if "--fingerprint" in args else ""
chain = args[args.index("--chain") + 1] if "--chain" in args else ""
sent_psbt = ""
if command == "signtx":
    signtx_idx = args.index("signtx")
    sent_psbt = args[signtx_idx + 1] if signtx_idx + 1 < len(args) else ""
    if "--stdin" not in cli_args or "signtx" not in stdin_args:
        raise RuntimeError("Expected signtx over --stdin")
    if not sent_psbt or not base64.b64decode(sent_psbt, validate=True).startswith(b"psbt\xff"):
        raise RuntimeError("Expected valid base64 PSBT on stdin")
log_entry = {"command": command, "requested": requested, "chain": chain, "fingerprint": state["fingerprint"]}
if sent_psbt:
    log_entry["sent_psbt"] = sent_psbt
with open(state["log"], "a", encoding="utf8") as output:
    output.write(json.dumps(log_entry) + "\n")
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
elif command == "signtx":
    print(json.dumps({"psbt": state["sign_psbt"]}))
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
    QString sign_psbt;
    void set(bool hold, const QString& fingerprint, const QString& error, bool hold_descriptors = false) {
        const QJsonObject value{{"hold", hold}, {"fingerprint", fingerprint}, {"error", error}, {"log", log}, {"entered", entered}, {"hold_descriptors", hold_descriptors}, {"receive", receive}, {"internal", internal}, {"sign_psbt", sign_psbt}};
        QFile output{state}; if (!output.open(QIODevice::WriteOnly | QIODevice::Truncate)) throw std::runtime_error("Signer state unavailable");
        const auto json = QJsonDocument{value}.toJson(); if (output.write(json) != json.size()) throw std::runtime_error("Signer state write failed");
    }
    int calls() const { QFile input{log}; if (!input.open(QIODevice::ReadOnly)) return 0; return input.readAll().count('\n'); }
    QList<QJsonObject> callLog() const {
        QList<QJsonObject> entries;
        QFile input{log};
        if (!input.open(QIODevice::ReadOnly)) return entries;
        for (const QByteArray& line : input.readAll().split('\n')) {
            if (line.trimmed().isEmpty()) continue;
            entries.append(QJsonDocument::fromJson(line).object());
        }
        return entries;
    }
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
template <typename Work>
auto RunWalletAction(const std::shared_ptr<walletopening::Session>& opening, Work work)
    -> std::invoke_result_t<Work, interfaces::Wallet&>
{
    using Value = std::invoke_result_t<Work, interfaces::Wallet&>;
    struct State {
        std::mutex mutex;
        std::optional<Value> value;
        std::exception_ptr error;
        std::atomic_bool finished{false};
    };
    auto action = opening->startAction();
    if (!action) throw std::runtime_error("Wallet action unavailable");
    auto state = std::make_shared<State>();
    const auto submitted = opening->perform(
        action,
        std::move(work),
        [state](Value value) {
            {
                std::lock_guard lock{state->mutex};
                state->value.emplace(std::move(value));
            }
            state->finished.store(true);
        },
        [state](std::exception_ptr e) {
            {
                std::lock_guard lock{state->mutex};
                state->error = std::move(e);
            }
            state->finished.store(true);
        });
    if (!submitted) throw std::runtime_error("Wallet action submission rejected");
    if (!QTest::qWaitFor([state] { return state->finished.load(); }, 30'000)) {
        throw std::runtime_error("Timed out waiting for wallet strand action");
    }
    if (state->error) std::rethrow_exception(state->error);
    return std::move(*state->value);
}

std::string EncodePsbtBase64(const PartiallySignedTransaction& psbt)
{
    DataStream ss{};
    ss << psbt;
    return EncodeBase64(ss.str());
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
        auto* review = qmltest::Find(m_app, "sendReviewButton");
        QVERIFY(review);
        // macOS buttons normally keep text focus; exercise the Linux focus
        // handoff too, without pre-blurring the amount or bypassing the click.
        QVERIFY(review->setProperty("focusPolicy", Qt::StrongFocus));
        QSignalSpy reviewed{review, SIGNAL(clicked())};
        QVERIFY(qmltest::Click(m_app, "sendReviewButton"));
        QCOMPARE(reviewed.count(), 1);
        QVERIFY(qmltest::WaitForVisible(m_app, "sendTransactionReviewPage"));
        QTRY_VERIFY(qmltest::Find(m_app, "transactionReviewPopup")->property("opened").toBool());
        QVERIFY(!qmltest::Find(m_app, "sendTransactionReviewSendButton")->property("visible").toBool());
        QVERIFY(qmltest::Find(m_app, "sendTransactionReviewSaveButton")->property("visible").toBool());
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
        // A key at the maximum BIP32 depth still decodes as a valid public key,
        // so the form accepts it, but Core cannot derive /0/* from it. The real
        // importDescriptors call then fails after createWallet has succeeded.
        auto key = DecodeExtPubKey(xpub.toStdString()); QVERIFY(key.pubkey.IsValid());
        key.nDepth = std::numeric_limits<unsigned char>::max();
        CExtPubKey child; QVERIFY(!key.Derive(child, 0));
        const auto underivable = QString::fromStdString(EncodeExtPubKey(key));
        QVERIFY(DecodeExtPubKey(underivable.toStdString()).pubkey.IsValid());

        auto* controller = qmltest::Model<WalletController>(m_app, "walletController"); QVERIFY(controller);
        const QDir wallet_dir{QString::fromStdString(qmltest::Call(m_app, [](interfaces::Node* node) { return node->walletLoader().getWalletDir(); }))};
        const QString name{QStringLiteral("xpub-import-fails")};
        const auto path = wallet_dir.filePath(name);
        QVERIFY(!QFileInfo::exists(path));

        const std::unique_ptr<WalletCreationModel> editor{controller->creation()->newCreation()}; QVERIFY(editor);
        editor->chooseKind(WalletCreationModel::WatchOnly);
        editor->name()->edit(name); editor->extendedPublicKey()->edit(underivable);
        QTRY_VERIFY(editor->canCreate());
        auto* operation = editor->create({}, {}); QVERIFY(operation); QVERIFY(operation->accepted());
        QTRY_VERIFY_WITH_TIMEOUT(operation->terminal(), 30'000);

        // The report: storage was created, setup did not finish, do not retry.
        QCOMPARE(operation->phase(), WalletLifecycleOperation::Partial);
        QVERIFY(operation->outcomeKnown());
        QCOMPARE(operation->result().effect, WalletLifecycleOperationResult::SetupIncomplete);
        QCOMPARE(operation->error().code, QStringLiteral("SetupIncomplete"));
        QVERIFY2(operation->error().message.contains("Failed to import descriptors"), qPrintable(operation->error().message));
        QVERIFY(!operation->error().recovery.isEmpty());
        QCOMPARE(operation->result().recovery_paths.size(), 1);
        QCOMPARE(QFileInfo{operation->result().recovery_paths.front()}.canonicalFilePath(), QFileInfo{path}.canonicalFilePath());
        QVERIFY(!operation->resultWallet()); QVERIFY(!operation->canOpenResult()); QVERIFY(!operation->canRetry());
        QVERIFY(!controller->walletForName(name));

        // The disk agrees with the report: the wallet exists, is listed, is not
        // loaded, and holds no descriptors.
        QVERIFY(QFileInfo::exists(path));
        QVERIFY(Contains(qmltest::Rpc(m_app, "listwalletdir").find_value("wallets"), name.toStdString()));
        QVERIFY(!Contains(qmltest::Rpc(m_app, "listwallets"), name.toStdString()));
        qmltest::Rpc(m_app, "loadwallet", qmltest::Json("[\"" + name.toStdString() + "\"]"));
        QCOMPARE(qmltest::Rpc(m_app, "listdescriptors", {}, name).find_value("descriptors").size(), size_t{0});
        QVERIFY(!qmltest::Rpc(m_app, "getwalletinfo", {}, name).find_value("private_keys_enabled").get_bool());
        qmltest::Rpc(m_app, "unloadwallet", qmltest::Json("[\"" + name.toStdString() + "\"]"));

        // Creating again under that name is refused before Core is called.
        const std::unique_ptr<WalletCreationModel> again{controller->creation()->newCreation()}; QVERIFY(again);
        again->chooseKind(WalletCreationModel::WatchOnly);
        again->name()->edit(name); again->extendedPublicKey()->edit(xpub);
        QTRY_VERIFY(!again->name()->error().isEmpty());
        QVERIFY(!again->canCreate());
    }

    void invalidXpubDoesNotCreateWallet()
    {
        auto* controller = qmltest::Model<WalletController>(m_app, "walletController");
        QVERIFY(controller);
        OutcomeSpy created{controller->creation(), OutcomeSpy::Kind::Created};
        const QPointer<WalletLifecycleOperation> operation{controller->creation()->create(WalletCreationModel::WatchOnly, "invalid", "not an extended public key")}; QVERIFY(operation);
        QTRY_VERIFY(operation->terminal()); QVERIFY(!operation->errorText().isEmpty());
        QTRY_VERIFY(!controller->walletLoadInProgress());
        QCOMPARE(created.count(), 0);
        QCOMPARE(qmltest::Rpc(m_app, "listwallets").size(), 0U);
        QVERIFY(!AwaitWalletPathCheck(*controller, "invalid"));
    }

    // Phase 1 parity test (Concern 1 & 19):
    // Verify the app's three-phase external signing paths (ApprovalService /
    // FinalizeExternalApproval for both SegWit bech32 and Taproot bech32m with
    // explicit SIGHASH_ALL, plus walletbump::PrepareExternalSign /
    // FinalizeAndCommitExternal) run strictly on wallet/signer strands (zero GUI
    // borrow()) and produce identical stdin PSBTs, finalized witnesses, and
    // extracted transactions to Core's fillPSBT(sign=true) and signBumpTransaction.
    void threePhaseExternalSigningMatchesCoreOutput()
    {
        auto* keys = qmltest::CreateWallet(m_app, "parity-keys"); QVERIFY(keys);
        auto* dest_wallet = qmltest::CreateWallet(m_app, "parity-dest"); QVERIFY(dest_wallet);
        const auto family = ReadDescriptorFamily(m_app, keys->name());
        QVERIFY(!family.fingerprint.isEmpty());

        SignerProcessFixture fixture;
        fixture.receive = family.receive;
        fixture.internal = family.internal;
        fixture.set(false, family.fingerprint, {});

        auto* controller = qmltest::Model<WalletController>(m_app, "walletController"); QVERIFY(controller);
        auto* discovery = controller->creation()->signers(); QVERIFY(discovery); QTRY_VERIFY(discovery->configurationKnown());
        discovery->editPath(fixture.command()); QVERIFY(discovery->apply());
        QTRY_VERIFY(!discovery->pending()); QVERIFY2(discovery->fresh(), qPrintable(discovery->error().message));

        const std::unique_ptr<WalletCreationModel> editor{controller->creation()->newCreation()}; QVERIFY(editor);
        editor->chooseKind(WalletCreationModel::ExternalSigner);
        editor->name()->edit(QStringLiteral("parity-ext"));
        QTRY_VERIFY(editor->canCreate());
        auto* op = editor->create({}, {}); QVERIFY(op); QVERIFY(op->accepted());
        QTRY_VERIFY_WITH_TIMEOUT(op->terminal(), 30'000);
        QVERIFY2(op->resultWallet() != nullptr, qPrintable(op->error().message));
        auto* ext_model = op->resultWallet();
        const auto opening = ext_model->opening();
        QVERIFY(opening != nullptr);
        QVERIFY(opening->hasExternalSigner());

        // Fund one SegWit (bech32) UTXO and one Taproot (bech32m) UTXO on ext_model, then mature both.
        const std::string segwit_addr = qmltest::Rpc(m_app, "getnewaddress", qmltest::Json("[\"\", \"bech32\"]"), ext_model->name()).get_str();
        const std::string taproot_addr = qmltest::Rpc(m_app, "getnewaddress", qmltest::Json("[\"\", \"bech32m\"]"), ext_model->name()).get_str();
        const std::string dest_addr = qmltest::NewAddress(m_app, dest_wallet->name()).toStdString();
        qmltest::Rpc(m_app, "generatetoaddress", qmltest::Json("[1, \"" + segwit_addr + "\"]"));
        qmltest::Rpc(m_app, "generatetoaddress", qmltest::Json("[1, \"" + taproot_addr + "\"]"));
        qmltest::Rpc(m_app, "generatetoaddress", qmltest::Json("[101, \"" + dest_addr + "\"]"));
        QTRY_VERIFY(qmltest::Rpc(m_app, "listunspent", qmltest::Json("[100]"), ext_model->name()).size() >= 2);

        const auto find_utxo = [&](const std::string& addr) -> std::pair<std::string, int> {
            const auto unspent = qmltest::Rpc(m_app, "listunspent", qmltest::Json("[100]"), ext_model->name());
            for (const auto& entry : unspent.getValues()) {
                if (entry.find_value("address").get_str() == addr) {
                    return {entry.find_value("txid").get_str(), entry.find_value("vout").getInt<int>()};
                }
            }
            return {};
        };
        const auto segwit_utxo = find_utxo(segwit_addr);
        const auto taproot_utxo = find_utxo(taproot_addr);
        QVERIFY(!segwit_utxo.first.empty());
        QVERIFY(!taproot_utxo.first.empty());

        const auto latest_signtx_entry = [&]() -> QJsonObject {
            const auto entries = fixture.callLog();
            for (qsizetype i = entries.size() - 1; i >= 0; --i) {
                if (entries[i].value(QStringLiteral("command")).toString() == QStringLiteral("signtx")) {
                    return entries[i];
                }
            }
            return {};
        };

        CTransactionRef taproot_signed_tx;
        const std::array<std::tuple<std::string, std::pair<std::string, int>, bool>, 2> cases{{
            {"bech32", segwit_utxo, false},
            {"bech32m", taproot_utxo, true},
        }};
        uint64_t attempt_seq{0};
        for (const auto& [addr_type, utxo, is_taproot] : cases) {
            const std::string inputs_json = "[{\"txid\":\"" + utxo.first + "\",\"vout\":" + std::to_string(utxo.second) + "}]";
            const std::string opts_json = "{\"add_inputs\":false,\"replaceable\":true,\"feeRate\":0.00001000,\"change_type\":\"" + addr_type + "\"}";
            const auto funded = qmltest::Rpc(m_app, "walletcreatefundedpsbt",
                qmltest::Json("[" + inputs_json + ", {\"" + dest_addr + "\": 1.0}, 0, " + opts_json + ", true]"),
                ext_model->name());
            const std::string unsigned_b64 = funded.find_value("psbt").get_str();
            const auto decoded_unsigned = DecodeBase64PSBT(unsigned_b64);
            QVERIFY(decoded_unsigned.has_value());

            // Sign with parity-keys (unfinalized partial sigs with explicit SIGHASH_ALL).
            const auto processed = qmltest::Rpc(m_app, "walletprocesspsbt",
                qmltest::Json("[\"" + unsigned_b64 + "\", true, \"ALL\", true, false]"),
                keys->name());
            const std::string signed_b64 = processed.find_value("psbt").get_str();
            if (is_taproot) {
                const auto decoded_partial = DecodeBase64PSBT(signed_b64);
                QVERIFY(decoded_partial.has_value());
                QCOMPARE(decoded_partial->inputs.size(), size_t{1});
                // Taproot signed with explicit SIGHASH_ALL has a 65-byte Schnorr key-path sig ending in 0x01.
                QCOMPARE(decoded_partial->inputs[0].m_tap_key_sig.size(), size_t{65});
                QCOMPARE(decoded_partial->inputs[0].m_tap_key_sig.back(), static_cast<unsigned char>(SIGHASH_ALL));
            }
            fixture.sign_psbt = QString::fromStdString(signed_b64);
            fixture.set(false, family.fingerprint, {});

            // 1a. Core reference path on wallet strand via Session::perform (never GUI borrow()).
            const auto [core_err, psbt_core, core_complete] = RunWalletAction(opening, [&](interfaces::Wallet& wallet) {
                PartiallySignedTransaction doc = *decoded_unsigned;
                bool complete{false};
                auto err = wallet.fillPSBT({.sign = false, .bip32_derivs = true}, nullptr, doc, complete);
                if (!err) err = wallet.fillPSBT({.sign = true, .bip32_derivs = true}, nullptr, doc, complete);
                return std::tuple{err, std::move(doc), complete};
            });
            QVERIFY(!core_err.has_value());
            QVERIFY(core_complete);
            PartiallySignedTransaction psbt_core_copy = psbt_core;
            CMutableTransaction tx_core;
            QVERIFY(FinalizeAndExtractPSBT(psbt_core_copy, tx_core));
            const QJsonObject core_signtx = latest_signtx_entry();
            QCOMPARE(core_signtx.value(QStringLiteral("chain")).toString(), QStringLiteral("regtest"));
            QCOMPARE(core_signtx.value(QStringLiteral("requested")).toString(), family.fingerprint);
            const auto core_sent = DecodeBase64PSBT(core_signtx.value(QStringLiteral("sent_psbt")).toString().toStdString());
            QVERIFY(core_sent.has_value());

            // 1b. Production 3-phase ApprovalService path (PrepareExternalApproval -> Session::runExternalSign
            //     -> MakeCoreExternalSigner -> SignExternalPsbt -> FinalizeExternalApproval).
            const auto proof = std::make_shared<const psbtfee::Analysis>(RunWalletAction(opening, [&](interfaces::Wallet& wallet) {
                std::map<COutPoint, CTxOut> verified;
                const auto tx = decoded_unsigned->GetUnsignedTx();
                std::vector<COutPoint> outpoints;
                outpoints.reserve(tx->vin.size());
                for (const auto& vin : tx->vin) outpoints.push_back(vin.prevout);
                const auto coins = wallet.getCoins(outpoints);
                for (size_t i = 0; i < outpoints.size() && i < coins.size(); ++i) {
                    verified.emplace(outpoints[i], coins[i].txout);
                }
                auto analysis = psbtfee::Analyze(*decoded_unsigned, verified);
                analysis.wallet_prepared = true;
                return analysis;
            }));
            QCOMPARE(proof->state, psbtfee::State::Known);
            QVERIFY(proof->amount.has_value());

            struct ApprovalWait {
                std::mutex mutex;
                walletsigning::ApprovalSnapshot latest;
                std::atomic_bool done{false};
            };
            auto wait = std::make_shared<ApprovalWait>();
            auto approval = std::make_shared<walletsigning::ApprovalService>(opening, [wait](walletsigning::ApprovalSnapshot snap) {
                const bool terminal = !snap.in_flight && (snap.phase == walletsigning::ApprovalPhase::Complete
                    || snap.phase == walletsigning::ApprovalPhase::Partial
                    || snap.phase == walletsigning::ApprovalPhase::Failed
                    || snap.phase == walletsigning::ApprovalPhase::Uncertain
                    || snap.phase == walletsigning::ApprovalPhase::Unverified
                    || snap.phase == walletsigning::ApprovalPhase::Closed);
                {
                    std::lock_guard lock{wait->mutex};
                    wait->latest = std::move(snap);
                }
                if (terminal) wait->done.store(true);
            });
            const auto close_approval = qScopeGuard([&] { approval->close(); });
            const uint64_t review_id = ++attempt_seq;
            QVERIFY(approval->reviewChanged(review_id, 1));
            auto retained = walletopening::RetainValues<walletsigning::Request>(opening, [&] {
                return std::make_unique<walletsigning::Request>(
                    MakeTransactionRef(*decoded_unsigned->GetUnsignedTx()),
                    std::make_shared<const PartiallySignedTransaction>(*decoded_unsigned),
                    proof,
                    proof->amount);
            });
            QVERIFY(retained);
            QVERIFY(approval->request(review_id, review_id, 1, std::move(retained)));
            QTRY_VERIFY_WITH_TIMEOUT(wait->done.load(), 30'000);

            walletsigning::ApprovalSnapshot final_snap;
            {
                std::lock_guard lock{wait->mutex};
                final_snap = wait->latest;
            }
            QCOMPARE(final_snap.phase, walletsigning::ApprovalPhase::Complete);
            QVERIFY(final_snap.result != nullptr);
            QCOMPARE(final_snap.result->error, walletsigning::Error::None);
            QVERIFY(final_snap.result->signed_transaction != nullptr);
            QVERIFY(final_snap.result->document != nullptr);

            // Verify stdin PSBT sent by 3-phase adapter matches Core's unsigned tx and derivation metadata.
            const QJsonObject app_signtx = latest_signtx_entry();
            QCOMPARE(app_signtx.value(QStringLiteral("chain")).toString(), QStringLiteral("regtest"));
            QCOMPARE(app_signtx.value(QStringLiteral("requested")).toString(), family.fingerprint);
            const auto app_sent = DecodeBase64PSBT(app_signtx.value(QStringLiteral("sent_psbt")).toString().toStdString());
            QVERIFY(app_sent.has_value());
            QCOMPARE(app_sent->GetUnsignedTx()->GetHash(), core_sent->GetUnsignedTx()->GetHash());
            QCOMPARE(app_sent->inputs.size(), core_sent->inputs.size());
            if (is_taproot) {
                QVERIFY(!app_sent->inputs[0].m_tap_bip32_paths.empty());
                QCOMPARE(app_sent->inputs[0].m_tap_bip32_paths, core_sent->inputs[0].m_tap_bip32_paths);
            } else {
                QVERIFY(!app_sent->inputs[0].hd_keypaths.empty());
                QCOMPARE(app_sent->inputs[0].hd_keypaths, core_sent->inputs[0].hd_keypaths);
            }

            // Verify finalized PSBT witnesses and extracted transaction match Core byte-for-byte.
            const auto& app_doc = *final_snap.result->document;
            QCOMPARE(app_doc.inputs.size(), psbt_core.inputs.size());
            for (size_t i = 0; i < psbt_core.inputs.size(); ++i) {
                QCOMPARE(app_doc.inputs[i].final_script_sig, psbt_core.inputs[i].final_script_sig);
                QCOMPARE(app_doc.inputs[i].final_script_witness.stack, psbt_core.inputs[i].final_script_witness.stack);
            }
            QCOMPARE(final_snap.result->signed_transaction->GetHash(), CTransaction{tx_core}.GetHash());
            QCOMPARE(final_snap.result->signed_transaction->GetWitnessHash(), CTransaction{tx_core}.GetWitnessHash());
            QCOMPARE(EncodeHexTx(*final_snap.result->signed_transaction), EncodeHexTx(CTransaction{tx_core}));
            if (is_taproot) taproot_signed_tx = final_snap.result->signed_transaction;
        }

        // 2. Broadcast the Taproot transaction and exercise real walletbump::Prepare ->
        //    walletbump::PrepareExternalSign -> SignExternalPsbt -> walletbump::FinalizeAndCommitExternal
        //    against Core's signBumpTransaction.
        QVERIFY(taproot_signed_tx != nullptr);
        const std::string orig_txid_hex = qmltest::Rpc(
            m_app, "sendrawtransaction", qmltest::Json("[\"" + EncodeHexTx(*taproot_signed_tx) + "\"]")).get_str();
        const Txid orig_txid = taproot_signed_tx->GetHash();
        QCOMPARE(orig_txid_hex, orig_txid.GetHex());
        QTRY_VERIFY_WITH_TIMEOUT(RunWalletAction(opening, [orig_txid](interfaces::Wallet& wallet) {
            return wallet.transactionCanBeBumped(orig_txid);
        }), 15'000);

        auto review = std::make_shared<walletbump::Prepared>();
        const auto bump_prep_review = RunWalletAction(opening, [&](interfaces::Wallet& wallet) {
            return walletbump::Prepare(wallet, QString::fromStdString(orig_txid_hex), /*target=*/1, review);
        });
        QCOMPARE(bump_prep_review.error, walletbump::Error::None);
        QVERIFY(bump_prep_review.review != nullptr);

        // Phase 1: walletbump::PrepareExternalSign on wallet strand.
        const auto ext_prep = RunWalletAction(opening, [&](interfaces::Wallet& wallet) {
            return walletbump::PrepareExternalSign(wallet, *bump_prep_review.review);
        });
        QVERIFY(!ext_prep.has_early_result);

        // Sign the replacement PSBT once with parity-keys (SIGHASH_ALL, unfinalized) as the device reply.
        const std::string bump_unsigned_b64 = EncodePsbtBase64(ext_prep.psbt);
        const auto bump_processed = qmltest::Rpc(m_app, "walletprocesspsbt",
            qmltest::Json("[\"" + bump_unsigned_b64 + "\", true, \"ALL\", true, false]"),
            keys->name());
        fixture.sign_psbt = QString::fromStdString(bump_processed.find_value("psbt").get_str());
        fixture.set(false, family.fingerprint, {});

        // Core reference: signBumpTransaction on wallet strand (uncommitted copy).
        const auto [bump_core_ok, bump_core] = RunWalletAction(opening, [&](interfaces::Wallet& wallet) {
            CMutableTransaction tx = bump_prep_review.review->transaction;
            const bool ok = wallet.signBumpTransaction(tx);
            return std::pair{ok, std::move(tx)};
        });
        QVERIFY(bump_core_ok);

        // Phase 2 (off wallet strand): SignExternalPsbt.
        const auto bump_signed = walletsigning::SignExternalPsbt(fixture.command().toStdString(), "regtest", ext_prep.psbt);
        QCOMPARE(bump_signed.status, walletsigning::ExternalSignStatus::Ok);
        QVERIFY(bump_signed.psbt.has_value());

        // Phase 3 (wallet strand): walletbump::FinalizeAndCommitExternal.
        const auto bump_commit = RunWalletAction(opening, [&](interfaces::Wallet& wallet) {
            return walletbump::FinalizeAndCommitExternal(wallet, *bump_prep_review.review, *bump_signed.psbt, {});
        });
        QVERIFY2(bump_commit.committed, qPrintable(bump_commit.message));
        QCOMPARE(bump_commit.error, walletbump::Error::None);
        QCOMPARE(bump_commit.txid, CTransaction{bump_core}.GetHash());

        const std::string committed_hex = qmltest::Rpc(
            m_app, "getrawtransaction", qmltest::Json("[\"" + bump_commit.txid.GetHex() + "\"]")).get_str();
        QCOMPARE(committed_hex, EncodeHexTx(CTransaction{bump_core}));
        const auto mempool = qmltest::Rpc(m_app, "getrawmempool");
        QVERIFY(Contains(mempool, bump_commit.txid.GetHex()));
        QVERIFY(!Contains(mempool, orig_txid_hex));
    }
};

std::unique_ptr<QObject> CreateWatchOnlyTests(BitcoinQmlApplication& app, WalletMode)
{
    return std::make_unique<WatchOnlyIntegrationTests>(app);
}

QStringList WatchOnlyTestArguments(const QString& selector)
{
    if (!selector.startsWith(QStringLiteral("commandLineSignerPreservesEffectiveConfiguration"))) return {};
    if (selector.contains(QStringLiteral("explicit-disabled"))) return {QStringLiteral("-signer=")};
    const auto mock = QStringLiteral(BITCOINQML_SIGNER_MOCK_SOURCE);
    const auto python = QStandardPaths::findExecutable(QStringLiteral("python3"));
    if (python.isEmpty() || !QFileInfo::exists(mock)) throw std::runtime_error("Pinned Core signer fixture/Python unavailable");
    return {QStringLiteral("-signer=") + python + QLatin1Char(' ') + QFileInfo(mock).absoluteFilePath()};
}

#include <test_watchonly.moc>
