// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <bitcoin-build-config.h> // IWYU pragma: keep
#include <qml/desktoprequestargs.h>
#include <qml/models/desktoprequestmodel.h>
#ifdef ENABLE_WALLET
#include <qml/models/bitcoinurimodel.h>
#endif
#include <test/mocks/manualexecutor.h>
#include <test/qt_test_registry.h>

#include <QCoreApplication>
#include <QFileOpenEvent>
#include <QPointer>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QtTest/QtTest>

#include <deque>
#include <functional>

namespace {
desktoprequest::Input MakeInput(int id, QString value = QStringLiteral("bitcoin:request"))
{
    Q_UNUSED(id);
    return {desktoprequest::Kind::Text, std::move(value), desktoprequest::Origin::Arguments};
}
} // namespace

class DesktopRequestTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void actualArgumentsKeepCoreOptionsBeforeRequestsOnly()
    {
        QByteArray executable{"bitcoin-core-app"}, option{"-regtest"}, uri{"bitcoin:request"}, injected{"-platform"};
        char* valid[]{executable.data(), option.data(), uri.data()};
        const auto parsed = desktoprequest::ParseArguments(3, valid, QStringLiteral("/captured"));
        QVERIFY(parsed.error.isEmpty());
        QCOMPARE(parsed.options_argc, 2);
        QCOMPARE(parsed.requests.size(), size_t{1});
        QCOMPARE(parsed.requests.front().value, QStringLiteral("bitcoin:request"));
        char* invalid[]{executable.data(), option.data(), uri.data(), injected.data()};
        const auto refused = desktoprequest::ParseArguments(4, invalid, QStringLiteral("/captured"));
        QVERIFY(!refused.error.isEmpty());
        QVERIFY(refused.requests.empty());
    }

    void argumentFilesUseCapturedDirectoryAndRejectRemoteAndInvalidUtf8()
    {
        QByteArray executable{"bitcoin-core-app"}, path{"draft.psbt"}, remote{"file://other-host/draft.psbt"}, invalid{1, static_cast<char>(0xff)};
        char* arguments[]{executable.data(), path.data()};
        const auto parsed = desktoprequest::ParseArguments(2, arguments, QStringLiteral("/captured"));
        QVERIFY(parsed.error.isEmpty());
        QVERIFY(parsed.requests.front().kind == desktoprequest::Kind::File);
        QCOMPARE(parsed.requests.front().value, QStringLiteral("/captured/draft.psbt"));
        arguments[1] = remote.data();
        QVERIFY(!desktoprequest::ParseArguments(2, arguments, QStringLiteral("/captured")).error.isEmpty());
        arguments[1] = invalid.data();
        QVERIFY(!desktoprequest::ParseArguments(2, arguments, QStringLiteral("/captured")).error.isEmpty());
    }

    void actualQtFileOpenQueuesBeforeReadinessAndFencesLateEvents()
    {
        DesktopRequestModel model{false};
        const auto finish = qScopeGuard([&] { model.close(); });
        model.installFileOpenHandler();
        QFileOpenEvent link{QUrl{QStringLiteral("bitcoin:request?amount=1")}};
        QVERIFY(QCoreApplication::sendEvent(QCoreApplication::instance(), &link));
        QCOMPARE(model.pendingCount(), 1);
        QVERIFY(!model.canInspect());
        QVERIFY(!model.error().isEmpty()); // Runtime wallet absence is explicit.

        QFileOpenEvent relative{QStringLiteral("relative-to-a-later-directory.psbt")};
        QVERIFY(QCoreApplication::sendEvent(QCoreApplication::instance(), &relative));
        QCOMPARE(model.pendingCount(), 1); // Never reinterpret a relative OS path.

        model.dismiss();
        QCOMPARE(model.pendingCount(), 0);

        QFileOpenEvent invalid{QUrl{}};
        QVERIFY(QCoreApplication::sendEvent(QCoreApplication::instance(), &invalid));
        QVERIFY(!model.error().isEmpty());
        QVERIFY(model.canDismiss());
        model.dismiss();
        QVERIFY(model.error().isEmpty());

        model.close();
        QFileOpenEvent late{QUrl{QStringLiteral("bitcoin:late")}};
        QVERIFY(QCoreApplication::sendEvent(QCoreApplication::instance(), &late));
        QCOMPARE(model.pendingCount(), 0);
        QVERIFY(model.state() == DesktopRequestModel::State::Stopped);
    }

    void capacityAndByteBudgetRejectWholeBatchAtomically()
    {
        DesktopRequestModel model{false};
        std::vector<desktoprequest::Input> fifteen;
        for (int index = 1; index <= 15; ++index) fifteen.push_back(MakeInput(index));
        QVERIFY(model.enqueue(std::move(fifteen)));
        QCOMPARE(model.pendingCount(), 15);
        QVERIFY(!model.enqueue({MakeInput(16), MakeInput(17)}));
        QCOMPARE(model.pendingCount(), 15);
        QVERIFY(model.enqueue({MakeInput(16)}));
        QCOMPARE(model.pendingCount(), 16);
        QVERIFY(!model.enqueue({MakeInput(17)}));

        DesktopRequestModel budgeted{false};
        std::vector<desktoprequest::Input> large;
        for (int index = 1; index <= 4; ++index) {
            large.push_back(MakeInput(index, QString(desktoprequest::MAX_INPUT_CHARS, QLatin1Char{'x'})));
        }
        QVERIFY(budgeted.enqueue(std::move(large)));
        QVERIFY(!budgeted.enqueue({MakeInput(5)}));
        QCOMPARE(budgeted.pendingCount(), 4);
    }

#ifdef ENABLE_WALLET
    void defersInspectionUntilReadyAndTransfersOwnershipOnTake()
    {
        ManualExecutor commands;
        std::deque<std::function<void()>> gui;
        const auto post = [&](auto turn) { gui.push_back(std::move(turn)); };
        const auto drain = [&] {
            do {
                commands.drain();
                while (!gui.empty()) {
                    auto turn = std::move(gui.front());
                    gui.pop_front();
                    turn();
                }
            } while (!commands.quiescent());
        };
        BitcoinUriModel factory;
        factory.setServices(post, &commands.executor());
        DesktopRequestModel model{true};
        model.setFactory(&factory);
        const auto finish = qScopeGuard([&] { model.close(); factory.close(); drain(); });

        QVERIFY(model.enqueue({MakeInput(1)}));
        QCOMPARE(model.pendingCount(), 1);
        QVERIFY(!model.canInspect());
        model.inspectNext();
        QVERIFY(!model.pendingRequest());

        model.setReady(true);
        drain();
        QVERIFY(model.pendingRequest());
        QCOMPARE(model.pendingCount(), 0);
        const auto original = model.pendingRequest()->requestId();
        QObject recipient_view;
        auto* operation = model.takePendingRequest(&recipient_view);
        QVERIFY(operation);
        QCOMPARE(operation->requestId(), original);
        QVERIFY(!model.pendingRequest());

        model.close();
        factory.close();
        delete operation;
        drain();
        QVERIFY(commands.quiescent());
    }

    void automaticInspectionKeepsOneOwnedPresentation_data()
    {
        QTest::addColumn<bool>("reentrant_close");
        QTest::newRow("close-after-receipt") << false;
        QTest::newRow("close-reentrantly") << true;
    }

    void automaticInspectionKeepsOneOwnedPresentation()
    {
        QFETCH(bool, reentrant_close);
        ManualExecutor commands;
        std::deque<std::function<void()>> gui;
        const auto post = [&](auto turn) { gui.push_back(std::move(turn)); };
        const auto drain = [&] {
            do {
                commands.drain();
                while (!gui.empty()) {
                    auto turn = std::move(gui.front());
                    gui.pop_front();
                    turn();
                }
            } while (!commands.quiescent());
        };
        BitcoinUriModel factory;
        factory.setServices(post, &commands.executor());
        DesktopRequestModel model{true};
        model.setFactory(&factory);
        const auto finish = qScopeGuard([&] { model.close(); factory.close(); drain(); });

        bool retired_first{false};
        quint64 first{0};
        if (reentrant_close) {
            connect(&model, &DesktopRequestModel::pendingRequestChanged, &model, [&] {
                if (!retired_first && model.pendingRequest()) {
                    retired_first = true;
                    first = model.pendingRequest()->requestId();
                    model.closePendingRequest();
                }
            });
        }
        QVERIFY(model.enqueue({MakeInput(1), MakeInput(2)}));
        model.setReady(true);
        drain();
        if (!reentrant_close) {
            QVERIFY(model.pendingRequest());
            first = model.pendingRequest()->requestId();
            QCOMPARE(model.pendingCount(), 1);
            model.inspectNext();
            QCOMPARE(model.pendingRequest()->requestId(), first);
            model.closePendingRequest();
            drain();
        }
        QCOMPARE(first, quint64{1});
        QVERIFY(model.pendingRequest());
        QCOMPARE(model.pendingRequest()->requestId(), quint64{2});
        QCOMPARE(model.pendingCount(), 0);
        model.close();
        factory.close();
        drain();
        QVERIFY(commands.quiescent());
    }

    void closeStopsFurtherAdmissionsAndClosesActiveInspection()
    {
        ManualExecutor commands;
        std::deque<std::function<void()>> gui;
        const auto post = [&](auto turn) { gui.push_back(std::move(turn)); };
        const auto drain = [&] {
            do {
                commands.drain();
                while (!gui.empty()) {
                    auto turn = std::move(gui.front());
                    gui.pop_front();
                    turn();
                }
            } while (!commands.quiescent());
        };
        BitcoinUriModel factory;
        factory.setServices(post, &commands.executor());
        DesktopRequestModel model{true};
        model.setFactory(&factory);
        const auto finish = qScopeGuard([&] { model.close(); factory.close(); drain(); });

        QVERIFY(model.enqueue({MakeInput(1), MakeInput(2)}));
        model.setReady(true);
        drain();
        QVERIFY(model.pendingRequest());
        const QPointer<PaymentImportOperation> inspection{model.pendingRequest()};
        model.close();
        QVERIFY(!model.enqueue({MakeInput(3)}));
        QCOMPARE(model.pendingCount(), 0);
        QVERIFY(model.state() == DesktopRequestModel::State::Stopped);
        factory.close();
        drain();
        QVERIFY(inspection);
        QVERIFY(commands.quiescent());
    }
#endif
};
BITCOINQML_REGISTER_QT_TEST(DesktopRequestTests)
#include <test_desktoprequest.moc>
