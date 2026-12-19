// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <addresstype.h>
#include <chainparams.h>
#include <key_io.h>
#include <qml/models/coinslistmodel.h>
#include <qml/models/sendrecipient.h>
#include <qml/models/sendrecipientslistmodel.h>
#include <qml/models/transactionreviewmodel.h>
#include <qml/models/walletmodel.h>
#include <qml/models/walletpsbtoperation.h>
#include <qml/models/walletsenddraft.h>
#include <qml/models/walletsendoperation.h>
#include <qml/walletsend.h>
#include <test/mocks/manualscheduler.h>
#include <test/mocks/manualwalletdrain.h>
#include <test/mocks/mockwallet.h>
#include <test/mocks/psbtfeefixture.h>
#include <test/mocks/walletmodelservices.h>
#include <test/qt_test_registry.h>

#include <QCoreApplication>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <memory>

namespace {
class OperationTestWallet final : public MockWallet
{
public:
    OperationTestWallet()
    {
        CMutableTransaction funding;
        funding.vin.emplace_back(COutPoint{Txid::FromUint256(uint256::ONE), 0});
        funding.vout.emplace_back(201'000, CScript{} << OP_TRUE);
        funding_tx = MakeTransactionRef(std::move(funding));

        create_transaction_fn = [this](const std::vector<wallet::CRecipient>& recipients, const wallet::CCoinControl&,
                                       bool, int& change_pos, CAmount& fee) -> util::Result<CTransactionRef> {
            CMutableTransaction tx;
            tx.vin.emplace_back(COutPoint{funding_tx->GetHash(), 0});
            CAmount sent{0};
            for (const auto& r : recipients) {
                tx.vout.emplace_back(r.nAmount, GetScriptForDestination(r.dest));
                sent += r.nAmount;
            }
            change_pos = static_cast<int>(tx.vout.size());
            tx.vout.emplace_back(201'000 - sent - 1'000, CScript{} << OP_TRUE);
            fee = 1'000;
            return MakeTransactionRef(std::move(tx));
        };
    }
    interfaces::WalletBalances getBalances() override
    {
        interfaces::WalletBalances b{};
        b.balance = wallet_balance;
        return b;
    }
    bool tryGetBalances(interfaces::WalletBalances& balances, uint256& block_hash) override
    {
        balances = getBalances();
        block_hash = uint256::ONE;
        return true;
    }
    CAmount getAvailableBalance(const wallet::CCoinControl&) override { return wallet_balance; }
    CTransactionRef getTx(const Txid& txid) override
    {
        return funding_tx && txid == funding_tx->GetHash() ? funding_tx : nullptr;
    }
    CTransactionRef funding_tx;
    bool isCrypted() override { return encrypted; }
    bool isLocked() override { return locked; }
    util::Expected<void, wallet::WalletError> unlock(const SecureString& pass) override
    {
        if (pass != password) {
            return util::Unexpected{wallet::WalletError{wallet::WalletErrorCode::PassphraseIncorrect, Untranslated("wrong")}};
        }
        locked = false;
        return {};
    }
    bool lock() override
    {
        if (fail_lock) return false;
        locked = true;
        return true;
    }
    std::optional<common::PSBTError> fillPSBT(const common::PSBTFillOptions& options, size_t* count,
                                              PartiallySignedTransaction& psbt, bool& complete) override
    {
        if (fill_psbt_fn) return fill_psbt_fn(options, count, psbt, complete);
        if (count) *count = 0;
        complete = false;
        return std::nullopt;
    }
    CAmount wallet_balance{2 * COIN};
    bool encrypted{false};
    bool locked{false};
    bool fail_lock{false};
    SecureString password{"secret"};
    std::function<std::optional<common::PSBTError>(const common::PSBTFillOptions&, size_t*, PartiallySignedTransaction&, bool&)> fill_psbt_fn;
};

void SetupValidRecipient(WalletModel& model)
{
    auto* recipients = model.sendRecipientList();
    QVERIFY(recipients);
    auto* recipient = recipients->currentRecipient();
    QVERIFY(recipient);
    recipient->address()->setAddress(QStringLiteral("bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4"));
    recipient->amount()->setSatoshi(100'000);
    model.setCustomFeeEnabled(true);
    model.setCustomFeeRate(QStringLiteral("5"));
}

void Pump(ManualScheduler& environment)
{
    environment.drain();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
}

void PrepareReview(WalletModel& model, ManualScheduler& environment)
{
    SetupValidRecipient(model);
    QVERIFY(QTest::qWaitFor([&] {
        Pump(environment);
        return !model.coinSelectionPending() && !model.sendRecipientList()->validationPending()
               && !model.customFeeTargetPending();
    }, 5000));
    const auto id = model.requestPrepareTransaction();
    QVERIFY(id);
    QVERIFY(QTest::qWaitFor([&] {
        Pump(environment);
        return !model.preparationBusy();
    }, 5000));
    QCOMPARE(model.preparationId(), id);
    QCOMPARE(model.preparationState(), WalletModel::PreparationState::PreparationReady);
    QVERIFY(model.currentTransaction());
}
} // namespace

class WalletOperationsTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        SelectParams(ChainType::MAIN);
    }

    void describeSendResultPreservesSignOnlyRelockMessageAndMapsAllErrors()
    {
        using Error = walletsend::Error;
        using State = SendOperation::State;

        const auto doc = std::make_shared<const PartiallySignedTransaction>(CMutableTransaction{}, 2);

        // Regression test: sign-only relock failure with a signed document must keep
        // the sign-only reassurance instead of being overwritten by the generic send text.
        {
            walletsend::Result res;
            res.document = doc;
            res.error = Error::Uncertain;
            res.relock_failed = true;
            const auto text = DescribeSendResult(res, /*sign_only=*/true);
            QCOMPARE(text.state, State::Uncertain);
            QVERIFY(text.message.contains(QStringLiteral("signed PSBT was not sent")));
            QVERIFY(text.message.contains(QStringLiteral("could not be relocked")));
        }

        // Sign-only relock failure without a signed document reports the generic relock warning.
        {
            walletsend::Result res;
            res.error = Error::Uncertain;
            res.relock_failed = true;
            const auto text = DescribeSendResult(res, /*sign_only=*/true);
            QCOMPARE(text.state, State::Uncertain);
            QVERIFY(text.message.contains(QStringLiteral("could not be relocked")));
            QVERIFY(!text.message.contains(QStringLiteral("signed PSBT")));
        }

        // Submit relock failure always becomes Uncertain with relock warning.
        {
            walletsend::Result res;
            res.error = Error::None;
            res.relock_failed = true;
            const auto text = DescribeSendResult(res, /*sign_only=*/false);
            QCOMPARE(text.state, State::Uncertain);
            QVERIFY(text.message.contains(QStringLiteral("could not be relocked")));
        }

        // Sign-only success (complete & partial), sign-only uncertain, sign-only signer error.
        {
            walletsend::Result full;
            full.document = doc;
            full.partial = false;
            QCOMPARE(DescribeSendResult(full, true).state, State::SignedOnly);

            walletsend::Result partial = full;
            partial.partial = true;
            QCOMPARE(DescribeSendResult(partial, true).state, State::PartiallySigned);

            walletsend::Result uncertain;
            uncertain.error = Error::Uncertain;
            const auto u = DescribeSendResult(uncertain, true);
            QCOMPARE(u.state, State::Uncertain);
            QVERIFY(u.message.contains(QStringLiteral("Signing may not have finished")));

            walletsend::Result signer_err;
            signer_err.error = Error::Signer;
            const auto s = DescribeSendResult(signer_err, true);
            QCOMPARE(s.state, State::Failed);
            QVERIFY(s.message.contains(QStringLiteral("Signing did not finish")));
        }

        // Quarantined document yields Unverified unless state is Uncertain.
        {
            walletsend::Result unverified;
            unverified.quarantined_document = doc;
            unverified.error = Error::UnverifiedSignatures;
            QCOMPARE(DescribeSendResult(unverified, false).state, State::Unverified);
        }

        // Exhaustive check of submit error mappings.
        const Error errors[] = {
            Error::InvalidStructure, Error::NeedsUnlock, Error::IncorrectPassphrase,
            Error::CannotSign, Error::InvalidFee, Error::ChangedTransaction,
            Error::Incomplete, Error::NeedsSignerApproval, Error::InvalidSignature,
            Error::UnverifiedSignatures, Error::UncommittedOutputs, Error::Signer,
            Error::Uncertain, Error::Cancelled, Error::Rejected, Error::NodePolicy, Error::None,
        };
        for (const auto err : errors) {
            walletsend::Result res;
            res.error = err;
            res.policy_error = QStringLiteral("policy rejected");
            const auto text = DescribeSendResult(res, false);
            QVERIFY(!text.message.isEmpty());
        }
    }

    void walletSendOperationHandlesMissingReviewAndUnavailableWallet()
    {
        ManualScheduler environment;
        auto wallet = std::make_shared<OperationTestWallet>();
        WalletModel model{WalletWithQueues(wallet, environment.executor()), nullptr,
            FeeReadServices{}, psbtfee::Services{}, backup::Services{}};
        ManualWalletDrain drain{environment, &model};
        QVERIFY(QTest::qWaitFor([&] { Pump(environment); return model.available(); }, 5000));

        // Starting send without a reviewed transaction reports Failed.
        {
            WalletSendOperation op{model, /*sign_only=*/false};
            QVERIFY(op.start());
            QCOMPARE(op.state(), SendOperation::State::Failed);
            QVERIFY(!op.error().isEmpty());
        }

        // Starting send after wallet becomes unavailable returns false cleanly.
        QVERIFY(drain.finish());
        QVERIFY(environment.quiescent());
        {
            WalletSendOperation op{model, /*sign_only=*/false};
            QVERIFY(!op.start());
        }
    }

    void walletPsbtOperationHandlesCancelStaleAndErrorStates()
    {
        ManualScheduler environment;
        auto wallet = std::make_shared<OperationTestWallet>();
        WalletModel model{WalletWithQueues(wallet, environment.executor()), nullptr,
            FeeReadServices{}, psbtfee::Services{}, backup::Services{}};
        ManualWalletDrain drain{environment, &model};
        QVERIFY(QTest::qWaitFor([&] { Pump(environment); return model.available(); }, 5000));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PrepareReview(model, environment);

        // 1. Save to existing file triggers confirmation; cancel() closes the export and publishes Cancelled.
        const QString existing_path = dir.filePath(QStringLiteral("existing.psbt"));
        {
            QFile f{existing_path};
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write("keep"), 4);
        }
        {
            WalletPsbtOperation op{model, PsbtOperation::Kind::Save};
            QVERIFY(op.start(existing_path, {}));
            QVERIFY(QTest::qWaitFor([&] {
                Pump(environment);
                return model.fileExportOperation() && model.fileExportOperation()->confirmationRequired();
            }, 5000));
            QVERIFY(!op.finished());
            op.cancel();
            QCOMPARE(op.state(), PsbtOperation::State::Cancelled);
            QVERIFY(QTest::qWaitFor([&] { Pump(environment); return !model.psbtActionBusy(); }, 5000));
            QFile f{existing_path};
            QVERIFY(f.open(QIODevice::ReadOnly));
            QCOMPARE(f.readAll(), QByteArray("keep"));
        }

        // 2. Save to new path succeeds and publishes Saved.
        const QString fresh_path = dir.filePath(QStringLiteral("fresh.psbt"));
        {
            WalletPsbtOperation op{model, PsbtOperation::Kind::Save};
            QVERIFY(op.start(fresh_path, {}));
            QVERIFY(QTest::qWaitFor([&] { Pump(environment); return op.finished(); }, 5000));
            QCOMPARE(op.state(), PsbtOperation::State::Saved);
        }

        // 3. Import of missing file publishes Failed with error text.
        {
            WalletPsbtOperation op{model, PsbtOperation::Kind::Import};
            QVERIFY(op.start(dir.filePath(QStringLiteral("does-not-exist.psbt")), {}));
            QVERIFY(QTest::qWaitFor([&] { Pump(environment); return op.finished(); }, 5000));
            QCOMPARE(op.state(), PsbtOperation::State::Failed);
            QVERIFY(!op.error().isEmpty());
        }

        // 4. Recheck on a non-broadcast review returns false cleanly (start refused).
        {
            WalletPsbtOperation op{model, PsbtOperation::Kind::Recheck};
            QVERIFY(!op.start({}, {}));
            QVERIFY(!op.finished());
        }

        // 5. Broadcast refusal on incomplete PSBT publishes Failed or refuses cleanly.
        {
            WalletPsbtOperation op{model, PsbtOperation::Kind::Broadcast};
            if (op.start({}, {})) {
                QVERIFY(QTest::qWaitFor([&] { Pump(environment); return op.finished(); }, 5000));
                QCOMPARE(op.state(), PsbtOperation::State::Failed);
            }
        }

        QVERIFY(drain.finish());
        QVERIFY(environment.quiescent());
    }

    void walletSendDraftAndPreparationOperationHandleCancelResetAndErrors()
    {
        ManualScheduler environment;
        auto wallet = std::make_shared<OperationTestWallet>();
        WalletModel model{WalletWithQueues(wallet, environment.executor()), nullptr,
            FeeReadServices{}, psbtfee::Services{}, backup::Services{}};
        ManualWalletDrain drain{environment, &model};
        QVERIFY(QTest::qWaitFor([&] { Pump(environment); return model.available(); }, 5000));

        WalletSendDraft draft{model};
        QVERIFY(draft.available());
        SetupValidRecipient(model);
        QVERIFY(QTest::qWaitFor([&] {
            Pump(environment);
            return model.capabilitiesKnown() && model.balanceKnown()
                   && !model.feeEstimatePending()
                   && !model.coinSelectionPending() && !model.sendRecipientList()->validationPending()
                   && !model.customFeeTargetPending();
        }, 5000));
        QVERIFY(!draft.draftVersion().isEmpty());
        QVERIFY(draft.draftReady());

        // 1. Cancel a running preparation operation mid-flight; resetDraft() is guarded while busy.
        {
            std::unique_ptr<PreparationOperation> prep{draft.startPreparation(std::nullopt)};
            QVERIFY(prep);
            QCOMPARE(prep->state(), PreparationOperation::State::Pending);
            const QString addr_before = model.sendRecipientList()->currentRecipient()->address()->address();
            draft.resetDraft();
            QCOMPARE(model.sendRecipientList()->currentRecipient()->address()->address(), addr_before);

            prep->cancel();
            QCOMPARE(prep->state(), PreparationOperation::State::Cancelled);
            QVERIFY(QTest::qWaitFor([&] { Pump(environment); return !model.preparationBusy(); }, 5000));
        }

        // 2. Successful preparation publishes Ready; resetDraft() clears recipients and manual coins when idle.
        {
            auto op1 = std::make_unique<WalletPreparationOperation>(model);
            QVERIFY(op1->start(std::nullopt));
            QVERIFY(QTest::qWaitFor([&] { Pump(environment); return op1->finished(); }, 5000));
            QCOMPARE(op1->state(), PreparationOperation::State::Ready);

            model.coinsListModel()->setManualInputSelection(true);
            draft.resetDraft();
            QVERIFY(model.sendRecipientList()->currentRecipient()->address()->address().isEmpty());
            QVERIFY(!model.coinsListModel()->manualInputSelection());
        }

        // 3. Preparation failure publishes Failed with error text.
        {
            SetupValidRecipient(model);
            wallet->wallet_balance = 0;
            wallet->create_transaction_fn = [](const std::vector<wallet::CRecipient>&, const wallet::CCoinControl&,
                                               bool, int&, CAmount&) -> util::Result<CTransactionRef> {
                return util::Error{Untranslated("Insufficient funds")};
            };
            QVERIFY(QTest::qWaitFor([&] {
                Pump(environment);
                return !model.coinSelectionPending() && !model.sendRecipientList()->validationPending()
                       && !model.customFeeTargetPending();
            }, 5000));
            std::unique_ptr<PreparationOperation> prep{draft.startPreparation(std::nullopt)};
            QVERIFY(prep);
            QVERIFY(QTest::qWaitFor([&] { Pump(environment); return prep->finished(); }, 5000));
            QCOMPARE(prep->state(), PreparationOperation::State::Failed);
            QVERIFY(!prep->error().isEmpty());
        }

        QVERIFY(drain.finish());
        QVERIFY(environment.quiescent());
    }
};

BITCOINQML_REGISTER_QT_TEST(WalletOperationsTests)
#include <test_walletoperations.moc>
