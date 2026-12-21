// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/flowdetailsmodel.h>
#include <test/qt_test_registry.h>
#include <QtTest/QtTest>
#include <atomic>
#include <memory>
#include <utility>

namespace {
QVariantMap Flow(int count, QString text = {}) {
    QVariantList outputs;
    for (int i = 0; i < count; ++i) {
        outputs.append(QVariantMap{{"id", QString::number(i)}, {"amountKnown", true}, {"amountSat", 1000}, {"dataText", text}});
    }
    return {{"inputs", QVariantList{QVariantMap{{"id", "input"}}}}, {"outputs", outputs}};
}
QVariantMap Row(QAbstractItemModel* model, int row) { return model->data(model->index(row, 0), Qt::UserRole).toMap(); }
QString Field(QAbstractItemModel* model, const QString& field) {
    QString result;
    for (int row = 0; row < model->rowCount(); ++row) {
        const auto value = Row(model, row);
        if (value.value("field").toString() == field) result += value.value("content").toString();
    }
    return result;
}
} // namespace

class FlowDetailsModelTests : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void publishSourcePopulatesRowsSynchronouslyAndTracksContext()
    {
        QObject original, successor;
        FlowDetailsModel model;
        QSignalSpy changed{&model, &FlowDetailsModel::snapshotChanged};
        model.publishSource(Flow(5, "original"), QVariantList{QVariantMap{{"label", "Alice"}, {"amountSat", 1000}}}, &original, 7);
        QVERIFY(!model.pending());
        QVERIFY(model.error().isEmpty());
        QCOMPARE(model.context(), &original);
        QCOMPARE(model.revision(), quint64{7});
        QCOMPARE(model.inputRows()->rowCount(), 1);
        QCOMPARE(model.outputRows()->rowCount(), 5);
        QCOMPARE(model.recipientRows()->rowCount(), 1);
        QCOMPARE(Row(model.outputRows(), 2).value("dataText").toString(), QStringLiteral("original"));
        QCOMPARE(changed.count(), 1);

        model.publishSource(Flow(3, "successor"), {}, &successor, 8);
        QCOMPARE(model.context(), &successor);
        QCOMPARE(model.revision(), quint64{8});
        QCOMPARE(model.outputRows()->rowCount(), 3);
        QCOMPARE(model.recipientRows()->rowCount(), 0);
        QVERIFY(!model.requestEntryDetails("outputs", 0, &original));
        QVERIFY(model.requestEntryDetails("outputs", 0, &successor));
    }

    void completeEntryKeepsAllLongFieldsBehindBoundedRows()
    {
        QObject context;
        FlowDetailsModel model;
        const QString text(131072, 'x');
        auto flow = Flow(1001);
        auto values = flow.value("outputs").toList();
        auto first = values[0].toMap();
        first["dataText"] = text;
        QVariantList requests;
        for (int i = 0; i < 20; ++i) requests.append(QVariantMap{{"requestId", QString::number(i)}});
        first["paymentRequests"] = requests;
        values[0] = first;
        flow["outputs"] = values;

        model.publishSource(flow, {}, &context, 4);
        QCOMPARE(model.outputRows()->rowCount(), 1001);
        const auto preview = Row(model.outputRows(), 0);
        QVERIFY(preview.value("textTruncated").toBool());
        QVERIFY(preview.value("dataText").toString().size() <= 1024);
        QCOMPARE(preview.value("paymentRequests").toList().size(), qsizetype{4});

        QVERIFY(model.requestEntryDetails("outputs", 0, &context));
        QVERIFY(!model.entryDetailsBusy());
        QCOMPARE(Field(model.entryDocument(), "dataText"), text);
        QCOMPARE(Field(model.entryDocument(), "paymentRequests[19].requestId"), QStringLiteral("19"));
        for (int i = 0; i < model.entryDocument()->rowCount(); ++i) {
            QVERIFY(Row(model.entryDocument(), i).value("content").toString().size() <= 1024);
        }
    }

    void capturedUnitReformatsRawRecipientAndEntryDocument()
    {
        QObject context;
        FlowDetailsModel model;
        const QVariantList recipient{QVariantMap{{"amountSat", 1000}, {"amount", "0.00001000 BTC"}, {"label", "original"}}};
        model.publishSource(Flow(1), recipient, &context, 1, {}, 0);
        model.publishSource(Flow(1), recipient, &context, 2, {}, 3);
        QCOMPARE(Row(model.recipientRows(), 0).value("amount").toString(), QLocale{}.toString(qlonglong{1000}) + QStringLiteral(" sats"));
        QVERIFY(model.requestEntryDetails("recipients", 0, &context));
        QCOMPARE(Field(model.entryDocument(), "amount"), QLocale{}.toString(qlonglong{1000}) + QStringLiteral(" sats"));
    }

    void invalidRecipientAndDestroyedContextHandleErrorsCleanly()
    {
        FlowDetailsModel model;
        auto context = std::make_unique<QObject>();
        model.publishSource(Flow(1), QVariantList{QVariantMap{{"label", "bad"}}}, context.get(), 1);
        QVERIFY(!model.error().isEmpty());
        QCOMPARE(model.outputRows()->rowCount(), 0);

        model.publishSource(Flow(4), {}, context.get(), 2);
        QVERIFY(model.error().isEmpty());
        QCOMPARE(model.outputRows()->rowCount(), 4);

        context.reset();
        QCOMPARE(model.context(), nullptr);
        QCOMPARE(model.outputRows()->rowCount(), 0);
        QVERIFY(model.error().isEmpty());
    }

    void resetCannotClearAReentrantSuccessorProjection()
    {
        QObject original, successor;
        FlowDetailsModel model;
        model.publishSource(Flow(3, "initial"), {}, &original, 1);
        bool replaced{false};
        connect(model.inputRows(), &QAbstractItemModel::modelAboutToBeReset, &model, [&] {
            if (std::exchange(replaced, true)) return;
            model.publishSource(Flow(7, "successor"), {}, &successor, 3);
        });
        model.publishSource(Flow(5, "obsolete"), {}, &original, 2);
        QVERIFY(replaced);
        QVERIFY(!model.pending());
        QVERIFY(model.error().isEmpty());
        QCOMPARE(model.context(), &successor);
        QCOMPARE(model.revision(), quint64{3});
        QCOMPARE(model.outputRows()->rowCount(), 7);
        QCOMPARE(Row(model.outputRows(), 0).value("dataText").toString(), QStringLiteral("successor"));
    }

    void closeDuringModelResetAndAnchorRelease()
    {
        QObject context;
        FlowDetailsModel model;
        const auto releases = std::make_shared<int>(0);
        struct Anchor {
            explicit Anchor(std::shared_ptr<int> count) : releases(std::move(count)) {}
            ~Anchor() { ++*releases; }
            std::shared_ptr<int> releases;
        };
        QSignalSpy changed{&model, &FlowDetailsModel::snapshotChanged};
        connect(model.inputRows(), &QAbstractItemModel::modelAboutToBeReset, &model, [&] { model.close(); });
        model.publishSource(Flow(30), {}, &context, 1, std::make_shared<Anchor>(releases));
        QCOMPARE(changed.count(), 0);
        QCOMPARE(model.inputRows()->rowCount(), 0);
        QCOMPARE(model.outputRows()->rowCount(), 0);
        QCOMPARE(*releases, 1);
        QVERIFY(!model.requestEntryDetails("outputs", 0, &context));
    }

    void quietCloseReleasesSnapshotWithoutSignals()
    {
        QObject context;
        FlowDetailsModel model;
        const auto releases = std::make_shared<int>(0);
        struct Anchor {
            explicit Anchor(std::shared_ptr<int> count) : releases(std::move(count)) {}
            ~Anchor() { ++*releases; }
            std::shared_ptr<int> releases;
        };
        model.publishSource(Flow(10, "kept"), {}, &context, 7, std::make_shared<Anchor>(releases));
        QCOMPARE(model.outputRows()->rowCount(), 10);
        QCOMPARE(*releases, 0);
        QSignalSpy notices{&model, &FlowDetailsModel::snapshotChanged};
        model.close();
        QCOMPARE(notices.count(), 0);
        QCOMPARE(model.outputRows()->rowCount(), 0);
        QCOMPARE(*releases, 1);
    }

    void identicalRepublishDoesNotResetRows()
    {
        QObject context;
        FlowDetailsModel model;
        const auto flow = Flow(4, "stable");
        const QVariantList recipients{QVariantMap{{"label", "Alice"}, {"amountSat", 1000}}};
        model.publishSource(flow, recipients, &context, 5);
        QCOMPARE(model.outputRows()->rowCount(), 4);
        QCOMPARE(model.recipientRows()->rowCount(), 1);

        QSignalSpy input_resets{model.inputRows(), &QAbstractItemModel::modelAboutToBeReset};
        QSignalSpy output_resets{model.outputRows(), &QAbstractItemModel::modelAboutToBeReset};
        QSignalSpy recipient_resets{model.recipientRows(), &QAbstractItemModel::modelAboutToBeReset};
        QSignalSpy changed{&model, &FlowDetailsModel::snapshotChanged};

        model.publishSource(flow, recipients, &context, 5);
        QCOMPARE(input_resets.count(), 0);
        QCOMPARE(output_resets.count(), 0);
        QCOMPARE(recipient_resets.count(), 0);
        QCOMPARE(changed.count(), 0);
        QCOMPARE(model.outputRows()->rowCount(), 4);
    }
};
BITCOINQML_REGISTER_QT_TEST(FlowDetailsModelTests)
#include <test_flowdetailsmodel.moc>
