// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/executor.h>
#include <qml/guithread.h>
#include <qml/models/bitcoinurimodel.h>
#include <qml/models/paymentimportoperation.h>
#include <qml/models/sendrecipientslistmodel.h>
#include <qml/models/walletmodel.h>
#include <qml/paymentimport.h>
#include <qml/psbtwork.h>
#include <qml/walletopening.h>
#include <test/mocks/manualexecutor.h>
#include <test/mocks/manualwalletdrain.h>
#include <test/mocks/mockwallet.h>
#include <test/mocks/psbtfeefixture.h>
#include <test/mocks/walletmodelservices.h>
#include <test/qt_test_registry.h>

#include <key_io.h>
#include <QCoreApplication>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QUrl>
#include <QtTest/QtTest>

namespace {
QString Address() { return QString::fromStdString(EncodeDestination(PKHash{uint160{std::vector<unsigned char>(20, 3)}})); }
QString OtherAddress() { return QString::fromStdString(EncodeDestination(PKHash{uint160{std::vector<unsigned char>(20, 7)}})); }
QString Uri() { return "bitcoin:" + Address() + "?amount=0.12345678&label=Public&message=Message"; }

std::shared_ptr<const PartiallySignedTransaction> Document()
{
    CMutableTransaction tx;
    tx.vin.emplace_back(COutPoint{Txid::FromHex("0101010101010101010101010101010101010101010101010101010101010101").value(), 0});
    tx.vout.emplace_back(1, CScript{} << OP_TRUE);
    return std::make_shared<const PartiallySignedTransaction>(tx, 2);
}

struct WalletFixture {
    ManualExecutor worker;
    std::shared_ptr<MockWallet> wallet{std::make_shared<MockWallet>()};
    std::unique_ptr<WalletModel> model;
    BitcoinUriModel importer;
    QObject view;

    WalletFixture()
    {
        auto shared = WalletWithQueues(walletopening::Source{wallet}, worker.executor());
        shared.services.shutdown = [core = shared.services.core, outcomes = shared.services.outcomes,
                                    io = shared.services.io, cleanup = shared.services.cleanup](auto done) {
            io->close();
            io->whenDrained([core, outcomes, cleanup, done = std::move(done)]() mutable {
                core->close();
                core->whenDrained([outcomes, cleanup, done = std::move(done)]() mutable {
                    outcomes->close();
                    outcomes->whenDrained([cleanup, done = std::move(done)]() mutable {
                        cleanup->close();
                        cleanup->whenDrained(std::move(done));
                    });
                });
            });
        };
        model = std::make_unique<WalletModel>(std::move(shared), nullptr, FeeReadServices{}, psbtfee::Services{}, backup::Services{});
        importer.setServices({}, &worker.executor());
        drain();
    }
    ~WalletFixture()
    {
        importer.close();
        bool drained{false};
        importer.whenDrained([&] { drained = true; });
        drain();
        if (model) {
            model->beginShutdown();
            drain();
            model.reset();
        }
        drain();
    }
    void drain()
    {
        for (int i = 0; i < 16; ++i) {
            worker.drain();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
            if (worker.quiescent()) break;
        }
    }
    SendRecipient* recipient() const { return model->sendRecipientList()->currentRecipient(); }
};
} // namespace

class PaymentImportTests : public QObject
{
    Q_OBJECT
    std::unique_ptr<ECC_Context> m_ecc;
private Q_SLOTS:
    void initTestCase() { m_ecc = std::make_unique<ECC_Context>(); }
    void cleanupTestCase() { m_ecc.reset(); }

    void pastedUriAppliesWithoutPromptingForItsOwnField()
    {
        WalletFixture f;
        f.recipient()->setAddress(OtherAddress());
        auto* op = f.importer.requestImportPaste(Uri(), BitcoinUriModel::InputField::AddressField,
                                                 f.model.get(), f.recipient(), &f.view);
        QVERIFY(op);
        op->use();
        f.drain();
        QCOMPARE(op->state(), PaymentImportOperation::State::Applied);
        QCOMPARE(f.recipient()->address()->address(), Address());
        QCOMPARE(f.recipient()->amount()->satoshi(), CAmount{12'345'678});
        QCOMPARE(f.recipient()->paymentRequestLabel(), QStringLiteral("Public"));
        QCOMPARE(f.recipient()->message(), QStringLiteral("Message"));
    }

    void multipleDroppedUrlsAreRejectedBeforeOpeningAnyPrefix()
    {
        paymentimport::Input input{paymentimport::Input::Kind::Drop, "file:///does-not-exist.psbt"};
        input.url_count = 2;
        const auto rejected = paymentimport::ReadSource(input);
        QCOMPARE(rejected.kind, paymentimport::Kind::Unknown);
        QCOMPARE(rejected.error, QStringLiteral("Drop one payment request or PSBT at a time."));

        WalletFixture f;
        auto* op = f.importer.requestImportDrop(2, QUrl{"file:///does-not-exist.psbt"}, {},
                                                f.model.get(), f.recipient(), &f.view);
        QVERIFY(op);
        op->use();
        f.drain();
        QCOMPARE(op->state(), PaymentImportOperation::State::Failed);
        QVERIFY(f.recipient()->address()->address().isEmpty());
    }

    void publicMatchingIncludesMessageButNeverPrivateNote()
    {
        const auto original = paymentimport::ReadSource({paymentimport::Input::Kind::Text, Uri()});
        const auto reordered = paymentimport::ReadSource({paymentimport::Input::Kind::Text,
            "BITCOIN:" + Address() + "?message=%4Dessage&label=Public&amount=0.12345678"});
        QCOMPARE(original.payment.address, reordered.payment.address);
        QCOMPARE(original.payment.amount, reordered.payment.amount);
        QCOMPARE(original.payment.label, reordered.payment.label);
        QCOMPARE(original.payment.message, reordered.payment.message);
        const auto changed = paymentimport::ReadSource({paymentimport::Input::Kind::Text, Uri() + "2"});

        senddraft::Recipient current;
        current.address = Address();
        current.amount_set = true;
        current.amount = *original.payment.amount;
        current.request_label = original.payment.label;
        current.message = original.payment.message;
        current.label = "Private bookkeeping";
        QVERIFY(paymentimport::MatchesPaymentRequest(current, original.payment));
        current.label = "Edited private note";
        QVERIFY(paymentimport::MatchesPaymentRequest(current, original.payment));
        QVERIFY(!paymentimport::MatchesPaymentRequest(current, changed.payment));
        current.message.clear();
        QVERIFY(!paymentimport::MatchesPaymentRequest(current, original.payment));
        current.message = original.payment.message;
        current.mode = senddraft::AmountMode::Maximum;
        QVERIFY(!paymentimport::MatchesPaymentRequest(current, original.payment));
        auto omitted = original.payment;
        omitted.amount.reset();
        QVERIFY(paymentimport::MatchesPaymentRequest(current, omitted));
    }

    void capturedFileSourceCannotBeReusedOrRevived()
    {
        ManualExecutor commands;
        BitcoinUriModel importer;
        QObject view;
        importer.setServices({}, &commands.executor());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path = dir.filePath("request-without-extension");
        {
            QFile file{path};
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write(Uri().toUtf8()), Uri().toUtf8().size());
        }
        auto* source = importer.captureImport(nullptr, nullptr, &view);
        QVERIFY(source);
        commands.drain();
        QCOMPARE(source->state(), PaymentImportOperation::State::Empty);
        QVERIFY(source->requestFile(QUrl::fromLocalFile(path)));
        QVERIFY(!source->requestFile(QUrl::fromLocalFile(path)));
        commands.drain();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        QCOMPARE(source->sourceKind(), PaymentImportOperation::SourceKind::PaymentSource);
        source->cancel();
        QVERIFY(!source->requestFile(QUrl::fromLocalFile(path)));
        commands.drain();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);

        auto* cancelled = importer.captureImport(nullptr, nullptr, &view);
        QVERIFY(cancelled);
        cancelled->cancel();
        QVERIFY(!cancelled->requestFile(QUrl::fromLocalFile(path)));
        commands.drain();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        importer.close();
        commands.drain();
    }

    void readerKeepsPublicMetadataSeparateFromPrivateNote()
    {
        const auto result = paymentimport::ReadSource({paymentimport::Input::Kind::Text, Uri()});
        QCOMPARE(result.kind, paymentimport::Kind::Payment);
        QCOMPARE(result.payment.address, Address());
        QCOMPARE(result.payment.amount, std::optional<CAmount>{12'345'678});
        QCOMPARE(result.payment.label, QStringLiteral("Public"));
        QCOMPARE(result.payment.message, QStringLiteral("Message"));
        QVERIFY(result.payment.private_note.isEmpty());
    }

    void localFileAndFileUrlBothReadPaymentRequest()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path = dir.filePath("payment");
        {
            QFile file{path};
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write(Uri().toUtf8()), Uri().toUtf8().size());
        }
        const auto local = paymentimport::ReadSource({paymentimport::Input::Kind::File, path});
        QCOMPARE(local.kind, paymentimport::Kind::Payment);
        QCOMPARE(local.payment.address, Address());
        const auto from_url = paymentimport::ReadSource({paymentimport::Input::Kind::File, QUrl::fromLocalFile(path).toString()});
        QCOMPARE(from_url.kind, paymentimport::Kind::Payment);
        QCOMPARE(from_url.payment.address, Address());
    }

    void boundedAndMalformedSourcesNeverBecomeCapabilities_data()
    {
        QTest::addColumn<QString>("text");
        QTest::newRow("malformed") << "bitcoin://" + Address();
        QTest::newRow("required") << "bitcoin:" + Address() + "?req-unknown=value";
        QTest::newRow("amount") << "bitcoin:" + Address() + "?amount=1.000000001";
        QTest::newRow("large") << QString(1024 * 1024 + 1, 'x');
    }
    void boundedAndMalformedSourcesNeverBecomeCapabilities()
    {
        QFETCH(QString, text);
        const auto result = paymentimport::ReadSource({paymentimport::Input::Kind::Text, text});
        QCOMPARE(result.kind, paymentimport::Kind::Unknown);
        QVERIFY(!result.error.isEmpty());
    }

    void psbtInspectionIsStandaloneAndRetainsOriginalDocument()
    {
        const auto parsed = paymentimport::ReadSource({paymentimport::Input::Kind::Text,
            QString::fromLatin1(psbtwork::SerializeRaw(*Document()).toBase64())});
        QCOMPARE(parsed.kind, paymentimport::Kind::Psbt);
        QVERIFY(parsed.psbt->document);
        const auto analyzed = paymentimport::AnalyzeSource(parsed);
        QCOMPARE(analyzed.kind, paymentimport::Kind::Psbt);
        QVERIFY(analyzed.psbt);
        QCOMPARE(psbtwork::SerializeRaw(*analyzed.psbt->document), psbtwork::SerializeRaw(*Document()));
    }

    void retryReadsFreshSourceWithoutCarryingOldApplyIntent()
    {
        WalletFixture f;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path = dir.filePath("delayed.txt");
        auto* op = f.importer.requestImportFile(path, f.model.get(), f.recipient(), &f.view);
        QVERIFY(op);
        op->use();
        f.drain();
        QCOMPARE(op->state(), PaymentImportOperation::State::Failed);

        {
            QFile file{path};
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write(Uri().toUtf8()), Uri().toUtf8().size());
        }
        op->retry();
        f.drain();
        QCOMPARE(op->state(), PaymentImportOperation::State::Inspecting);
        QVERIFY(op->canApply());
        QVERIFY(f.recipient()->address()->address().isEmpty());

        op->apply();
        QCOMPARE(op->state(), PaymentImportOperation::State::Applied);
        QCOMPARE(f.recipient()->address()->address(), Address());
    }

    void explicitUseWaitsForInspectionAndTarget()
    {
        WalletFixture f;
        auto* op = f.importer.requestImportText(Uri(), nullptr, nullptr, &f.view);
        QVERIFY(op);
        op->use();
        f.drain();
        QCOMPARE(op->state(), PaymentImportOperation::State::Inspecting);
        QVERIFY(!op->canApply());

        op->chooseTarget(f.model.get(), f.recipient());
        QCOMPARE(op->state(), PaymentImportOperation::State::Applied);
        QCOMPARE(f.recipient()->address()->address(), Address());
    }

    void replacementPromptIsOriginalSourceAndRevisionBound()
    {
        WalletFixture f;
        f.recipient()->setAddress(OtherAddress());
        f.recipient()->amount()->setSatoshi(50'000);
        auto* op = f.importer.requestImportText(Uri(), f.model.get(), f.recipient(), &f.view);
        QVERIFY(op);
        f.drain();
        QCOMPARE(op->state(), PaymentImportOperation::State::Inspecting);

        op->apply();
        QCOMPARE(op->state(), PaymentImportOperation::State::AwaitingReplacement);
        const auto old_prompt = op->promptId();
        QVERIFY(old_prompt != 0);

        // Wrong prompt id is ignored.
        op->replace(old_prompt + 1);
        QCOMPARE(op->state(), PaymentImportOperation::State::AwaitingReplacement);
        QCOMPARE(f.recipient()->address()->address(), OtherAddress());

        // Keeping draft returns to Inspecting and invalidates old prompt.
        op->keepDraft(old_prompt);
        QCOMPARE(op->state(), PaymentImportOperation::State::Inspecting);
        op->replace(old_prompt);
        QCOMPARE(op->state(), PaymentImportOperation::State::Inspecting);

        // Fresh apply gets a fresh prompt id and commits on replace().
        op->apply();
        QCOMPARE(op->state(), PaymentImportOperation::State::AwaitingReplacement);
        QVERIFY(op->promptId() != old_prompt);
        op->replace(op->promptId());
        QCOMPARE(op->state(), PaymentImportOperation::State::Applied);
        QCOMPARE(f.recipient()->address()->address(), Address());
    }

    void changedTargetRetiresOldReplacementAndRequiresFreshConsent()
    {
        WalletFixture f;
        f.recipient()->setAddress(OtherAddress());
        f.recipient()->amount()->setSatoshi(50'000);
        auto* op = f.importer.requestImportText(Uri(), f.model.get(), f.recipient(), &f.view);
        QVERIFY(op);
        f.drain();
        op->apply();
        QCOMPARE(op->state(), PaymentImportOperation::State::AwaitingReplacement);
        const auto old_prompt = op->promptId();

        // Draft changes after the overwrite prompt opened.
        f.recipient()->amount()->setSatoshi(75'000);
        op->replace(old_prompt);
        QCOMPARE(op->state(), PaymentImportOperation::State::AwaitingReplacement);
        QCOMPARE(op->outcome(), PaymentImportOperation::Outcome::StaleOutcome);
        QVERIFY(op->promptId() != old_prompt);
        QCOMPARE(f.recipient()->amount()->satoshi(), CAmount{75'000});

        // Old prompt still refused; fresh prompt applies cleanly.
        op->replace(old_prompt);
        QCOMPARE(f.recipient()->amount()->satoshi(), CAmount{75'000});
        op->replace(op->promptId());
        QCOMPARE(op->state(), PaymentImportOperation::State::Applied);
        QCOMPARE(f.recipient()->address()->address(), Address());
        QCOMPARE(f.recipient()->amount()->satoshi(), CAmount{12'345'678});
    }

    void psbtImportOpensWalletReviewAndCancelPreventsLateInstall()
    {
        WalletFixture f;
        const auto psbt_text = QString::fromLatin1(psbtwork::SerializeRaw(*Document()).toBase64());
        auto* op = f.importer.requestImportText(psbt_text, f.model.get(), f.recipient(), &f.view);
        QVERIFY(op);
        f.drain();
        QCOMPARE(op->sourceKind(), PaymentImportOperation::SourceKind::PsbtSource);
        QVERIFY(op->canReview());
        QVERIFY(op->canExport());
        QVERIFY(!op->exportId().isEmpty());

        op->openReview();
        QCOMPARE(op->state(), PaymentImportOperation::State::CreatingReview);
        op->cancel();
        f.drain();
        QCOMPARE(op->state(), PaymentImportOperation::State::Closed);
        QCOMPARE(f.model->currentTransaction(), nullptr);
    }

    void plainBitcoinUriParsesSynchronouslyWhileFileReadCancelsAndDrainsPool()
    {
        ManualExecutor worker;
        BitcoinUriModel importer;
        QObject view;
        importer.setServices({}, &worker.executor());
        auto* sync_op = importer.requestImportText(Uri(), nullptr, nullptr, &view);
        QVERIFY(sync_op);
        QCOMPARE(sync_op->state(), PaymentImportOperation::State::Inspecting);
        QCOMPARE(sync_op->address(), Address());
        QVERIFY(worker.quiescent());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path = dir.filePath("request.txt");
        {
            QFile file{path};
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write(Uri().toUtf8()), Uri().toUtf8().size());
        }
        auto* op = importer.requestImportFile(path, nullptr, nullptr, &view);
        QVERIFY(op);
        QCOMPARE(op->state(), PaymentImportOperation::State::Reading);
        op->close();
        importer.close();
        bool drained{false};
        importer.whenDrained([&] { drained = true; });
        worker.drain();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        QVERIFY(drained);
        QCOMPARE(op->state(), PaymentImportOperation::State::Closed);
        QVERIFY(worker.quiescent());
    }
};

BITCOINQML_REGISTER_QT_TEST(PaymentImportTests)
#include <test_paymentimport.moc>
