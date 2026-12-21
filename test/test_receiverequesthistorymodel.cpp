// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <QtTest/QtTest>

#include <qml/models/receiverequestentry.h>
#include <qml/models/receiverequesthistorymodel.h>
#include <qml/walletrequestdata.h>

#include <chainparams.h>
#include <chainparamsbase.h>
#include <consensus/amount.h>
#include <streams.h>
#include <util/chaintype.h>

#include <map>
#include <string>
#include <vector>

#include <QDateTime>
#include <QVariantList>
#include <QVariantMap>

namespace {
QmlRecentRequestEntry MakeEntry(int64_t id, const std::string& address, CAmount amount,
                                const std::string& label = {}, const std::string& message = {},
                                const std::string& note_self = {})
{
    QmlRecentRequestEntry entry;
    entry.id = id;
    entry.date = QDateTime::fromSecsSinceEpoch(1'700'000'000 + id);
    entry.recipient.address = address;
    entry.recipient.amount = amount;
    entry.recipient.label = label;
    entry.recipient.message = message;
    entry.recipient.noteSelf = note_self;
    return entry;
}

std::shared_ptr<const walletrequests::Snapshot> MakeSnapshot(std::vector<QmlRecentRequestEntry> entries)
{
    std::map<int64_t, walletrequests::Record> records;
    for (auto& entry : entries) {
        const auto id = entry.id;
        records.emplace(id, walletrequests::Record{std::move(entry), 1, {}});
    }
    return walletrequests::Prepare(std::make_shared<const walletopening::Identity>(), 1, records);
}

struct QtWidgetsSendCoinsRecipient
{
    static constexpr int CURRENT_VERSION{1};
    int nVersion{CURRENT_VERSION};
    std::string address;
    std::string label;
    CAmount amount{0};
    std::string message;
    std::string sPaymentRequest;
    std::string authenticatedMerchant;

    SERIALIZE_METHODS(QtWidgetsSendCoinsRecipient, obj)
    {
        READWRITE(obj.nVersion, obj.address, obj.label, obj.amount, obj.message, obj.sPaymentRequest, obj.authenticatedMerchant);
    }
};

struct QtWidgetsRecentRequestEntry
{
    static constexpr int CURRENT_VERSION{1};
    int nVersion{CURRENT_VERSION};
    int64_t id{0};
    QDateTime date;
    QtWidgetsSendCoinsRecipient recipient;

    SERIALIZE_METHODS(QtWidgetsRecentRequestEntry, obj)
    {
        unsigned int date_timet;
        SER_WRITE(obj, date_timet = static_cast<unsigned int>(obj.date.toSecsSinceEpoch()));
        READWRITE(obj.nVersion, obj.id, date_timet, obj.recipient);
        SER_READ(obj, obj.date = QDateTime::fromSecsSinceEpoch(date_timet));
    }
};
} // namespace

class ReceiveRequestHistoryModelTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void buildUriEmptyAddress();
    void buildUriPlainAddress();
    void buildUriWithAmountLabelMessage();
    void buildUriPreservesBech32Case();
    void buildUriUrlEncodesParams();
    void serializeRoundTripWithQmlExtension();
    void serializePaymentReceivedExtension();
    void serializeBaseEntryMatchesQtWidgetsFormat();
    void serializeQmlExtensionDoesNotBreakQtWidgetsFormat();
    void deserializeSkipsMalformed();
    void modelRolesMatchSnapshot();
    void snapshotOrdersSameSecondRequestsById();
    void entryByIdLookup();
    void matchingEntriesForAddressReturnsAllMatches();
    void maxIdReturnsHighest();
    void deserializeTruncatedBlob();
    void formatAmountBtcEdgeCases();
    void deserializeQtWidgetsRecipientBlob();
};

void ReceiveRequestHistoryModelTests::initTestCase()
{
    SelectBaseParams(ChainType::MAIN);
    SelectParams(ChainType::MAIN);
}

void ReceiveRequestHistoryModelTests::buildUriEmptyAddress()
{
    QCOMPARE(ReceiveRequestHistoryModel::BuildBitcoinUri("", 0, "", ""), QString{});
}

void ReceiveRequestHistoryModelTests::buildUriPlainAddress()
{
    const QString addr = "1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2";
    QCOMPARE(ReceiveRequestHistoryModel::BuildBitcoinUri(addr, 0, "", ""),
             QStringLiteral("bitcoin:") + addr);
}

void ReceiveRequestHistoryModelTests::buildUriWithAmountLabelMessage()
{
    const QString addr = "1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2";
    const QString uri = ReceiveRequestHistoryModel::BuildBitcoinUri(addr, 10000, "Alice", "pizza");
    QCOMPARE(uri, QStringLiteral("bitcoin:1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2?amount=0.00010000&label=Alice&message=pizza"));
}

void ReceiveRequestHistoryModelTests::buildUriPreservesBech32Case()
{
    const QString addr = "bc1qar0srrr7xfkvy5l643lydnw9re59gtzzwf5mdq";
    const QString uri = ReceiveRequestHistoryModel::BuildBitcoinUri(addr, 0, "", "");
    QCOMPARE(uri, QStringLiteral("bitcoin:bc1qar0srrr7xfkvy5l643lydnw9re59gtzzwf5mdq"));
}

void ReceiveRequestHistoryModelTests::buildUriUrlEncodesParams()
{
    const QString addr = "1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2";
    const QString uri = ReceiveRequestHistoryModel::BuildBitcoinUri(addr, 0, "Al ice & Bob", "hi=hello?x");
    QVERIFY(uri.contains("label=Al%20ice%20%26%20Bob"));
    QVERIFY(uri.contains("message=hi%3Dhello%3Fx"));
}

void ReceiveRequestHistoryModelTests::serializeRoundTripWithQmlExtension()
{
    const auto entry_in = MakeEntry(7, "1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2", 50000, "Alice", "lunch", "personal note");
    const std::string blob = walletrequests::Encode(entry_in);
    const auto decoded = walletrequests::Decode({blob});
    QCOMPARE(decoded.entries.size(), std::size_t{1});
    const auto& out = decoded.entries[0];
    QCOMPARE(out.id, int64_t{7});
    QCOMPARE(out.recipient.address, std::string{"1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2"});
    QCOMPARE(out.recipient.amount, CAmount{50000});
    QCOMPARE(out.recipient.label, std::string{"Alice"});
    QCOMPARE(out.recipient.message, std::string{"lunch"});
    QCOMPARE(out.recipient.noteSelf, std::string{"personal note"});
    QCOMPARE(out.date.toSecsSinceEpoch(), entry_in.date.toSecsSinceEpoch());
}

void ReceiveRequestHistoryModelTests::serializePaymentReceivedExtension()
{
    for (const std::string& note : {std::string{}, std::string{"Private"}}) {
        auto entry = MakeEntry(7, "1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2", 50000, "Alice", "lunch", note);
        entry.payment_received = true;
        const std::string blob = walletrequests::Encode(entry);
        const auto restored = walletrequests::Decode({blob}).entries;
        QCOMPARE(restored.size(), size_t{1});
        QVERIFY(restored.front().payment_received);
        QCOMPARE(restored.front().recipient.noteSelf, note);
        std::vector<uint8_t> bytes(blob.begin(), blob.end());
        DataStream stream{bytes};
        QtWidgetsRecentRequestEntry widgets_entry;
        stream >> widgets_entry;
        QCOMPARE(widgets_entry.recipient.amount, entry.recipient.amount);
        QCOMPARE(widgets_entry.recipient.address, entry.recipient.address);
        ReceiveRequestHistoryModel history;
        history.setSnapshot(MakeSnapshot({restored.front()}));
        QVERIFY(history.index(0).data(ReceiveRequestHistoryModel::UriRole).toString().isEmpty());
    }
}

void ReceiveRequestHistoryModelTests::serializeBaseEntryMatchesQtWidgetsFormat()
{
    const auto entry_in = MakeEntry(8, "1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2", 75000, "Alice", "lunch");
    const std::string blob = walletrequests::Encode(entry_in);

    std::vector<uint8_t> data(blob.begin(), blob.end());
    DataStream ss{data};
    QtWidgetsRecentRequestEntry out;
    ss >> out;

    QVERIFY(ss.empty());
    QCOMPARE(out.nVersion, QtWidgetsRecentRequestEntry::CURRENT_VERSION);
    QCOMPARE(out.id, int64_t{8});
    QCOMPARE(out.date.toSecsSinceEpoch(), entry_in.date.toSecsSinceEpoch());
    QCOMPARE(out.recipient.nVersion, QtWidgetsSendCoinsRecipient::CURRENT_VERSION);
    QCOMPARE(out.recipient.address, std::string{"1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2"});
    QCOMPARE(out.recipient.amount, CAmount{75000});
    QCOMPARE(out.recipient.label, std::string{"Alice"});
    QCOMPARE(out.recipient.message, std::string{"lunch"});
}

void ReceiveRequestHistoryModelTests::serializeQmlExtensionDoesNotBreakQtWidgetsFormat()
{
    const auto entry_in = MakeEntry(9, "1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2", 80000, "Alice", "lunch", "personal note");
    const std::string blob = walletrequests::Encode(entry_in);

    std::vector<uint8_t> data(blob.begin(), blob.end());
    DataStream ss{data};
    QtWidgetsRecentRequestEntry out;
    ss >> out;

    QCOMPARE(out.id, int64_t{9});
    QCOMPARE(out.date.toSecsSinceEpoch(), entry_in.date.toSecsSinceEpoch());
    QCOMPARE(out.recipient.address, std::string{"1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2"});
    QCOMPARE(out.recipient.amount, CAmount{80000});
    QCOMPARE(out.recipient.label, std::string{"Alice"});
    QCOMPARE(out.recipient.message, std::string{"lunch"});
    QVERIFY(!ss.empty());

    std::string note_self;
    ss >> note_self;
    QCOMPARE(note_self, std::string{"personal note"});
    QVERIFY(ss.empty());
}

void ReceiveRequestHistoryModelTests::deserializeSkipsMalformed()
{
    const auto good = MakeEntry(1, "1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2", 1000, "ok", "", "");
    const std::string good_blob = walletrequests::Encode(good);
    const std::string garbage = "\x01\x02\x03garbage";
    const auto decoded = walletrequests::Decode({garbage, good_blob, std::string{"\x00\xff", 2}});
    QCOMPARE(decoded.entries.size(), std::size_t{1});
    QCOMPARE(decoded.malformed, std::size_t{2});
    QCOMPARE(decoded.entries[0].id, int64_t{1});
}

void ReceiveRequestHistoryModelTests::modelRolesMatchSnapshot()
{
    ReceiveRequestHistoryModel model;
    model.setSnapshot(MakeSnapshot({MakeEntry(3, "1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2", 10000, "Alice", "lunch", "self")}));

    QCOMPARE(model.rowCount(), 1);
    const QModelIndex idx = model.index(0);
    QCOMPARE(model.data(idx, ReceiveRequestHistoryModel::IdRole).toString(), QString{"3"});
    QCOMPARE(model.data(idx, ReceiveRequestHistoryModel::AddressRole).toString(), QString{"1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2"});
    QCOMPARE(model.data(idx, ReceiveRequestHistoryModel::LabelRole).toString(), QString{"Alice"});
    QCOMPARE(model.data(idx, ReceiveRequestHistoryModel::MessageRole).toString(), QString{"lunch"});
    QCOMPARE(model.data(idx, ReceiveRequestHistoryModel::NoteSelfRole).toString(), QString{"self"});
    QCOMPARE(model.data(idx, ReceiveRequestHistoryModel::AmountSatRole).toLongLong(), qlonglong{10000});
    const auto selected_payload = ReceiveRequestHistoryModel::BuildBitcoinUri(
        model.data(idx, ReceiveRequestHistoryModel::AddressRole).toString(),
        model.data(idx, ReceiveRequestHistoryModel::AmountSatRole).toLongLong(),
        model.data(idx, ReceiveRequestHistoryModel::LabelRole).toString(),
        model.data(idx, ReceiveRequestHistoryModel::MessageRole).toString());
    QCOMPARE(selected_payload, QStringLiteral("bitcoin:1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2?amount=0.00010000&label=Alice&message=lunch"));
    QVERIFY(!selected_payload.contains(QStringLiteral("self")));
}

void ReceiveRequestHistoryModelTests::snapshotOrdersSameSecondRequestsById()
{
    ReceiveRequestHistoryModel model;
    auto ninth = MakeEntry(9, "1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2", 10000);
    auto tenth = MakeEntry(10, "1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2", 20000);
    tenth.date = ninth.date;
    model.setSnapshot(MakeSnapshot({std::move(ninth), std::move(tenth)}));

    QCOMPARE(model.rowCount(), 2);
    QCOMPARE(model.data(model.index(0), ReceiveRequestHistoryModel::IdRole).toString(), QString{"10"});
    QCOMPARE(model.data(model.index(1), ReceiveRequestHistoryModel::IdRole).toString(), QString{"9"});
}

void ReceiveRequestHistoryModelTests::entryByIdLookup()
{
    ReceiveRequestHistoryModel model;
    model.setSnapshot(MakeSnapshot({MakeEntry(42, "1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2", 1000, "lbl", "msg", "self")}));
    const auto hit = model.entryById("42");
    QVERIFY(hit.has_value());
    QCOMPARE(hit->recipient.label, std::string{"lbl"});
    QVERIFY(!model.entryById("nope").has_value());
}

void ReceiveRequestHistoryModelTests::matchingEntriesForAddressReturnsAllMatches()
{
    const std::string target{"1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2"};
    ReceiveRequestHistoryModel model;
    model.setSnapshot(MakeSnapshot({
        MakeEntry(1, target, 1000, "older"),
        MakeEntry(2, "bc1qar0srrr7xfkvy5l643lydnw9re59gtzzwf5mdq", 2000, "other"),
        MakeEntry(3, target, 3000, "newer", "memo", "self"),
    }));

    const QVariantList matches = model.matchingEntriesForAddress(QString::fromStdString(target));
    QCOMPARE(matches.size(), 2);

    const QVariantMap first{matches.at(0).toMap()};
    QCOMPARE(first.value(QStringLiteral("requestId")).toString(), QStringLiteral("3"));
    QCOMPARE(first.value(QStringLiteral("label")).toString(), QStringLiteral("newer"));
    QCOMPARE(first.value(QStringLiteral("message")).toString(), QStringLiteral("memo"));
    QCOMPARE(first.value(QStringLiteral("noteSelf")).toString(), QStringLiteral("self"));
    QCOMPARE(first.value(QStringLiteral("amountSat")).toLongLong(), qlonglong{3000});
    QCOMPARE(first.value(QStringLiteral("amountDisplay")).toString(), QStringLiteral("0.00003000"));
    QCOMPARE(first.value(QStringLiteral("address")).toString(), QString::fromStdString(target));

    const QVariantMap second{matches.at(1).toMap()};
    QCOMPARE(second.value(QStringLiteral("requestId")).toString(), QStringLiteral("1"));
    QCOMPARE(second.value(QStringLiteral("label")).toString(), QStringLiteral("older"));
    QVERIFY(model.matchingEntriesForAddress(QStringLiteral("not-this-address")).isEmpty());
}

void ReceiveRequestHistoryModelTests::maxIdReturnsHighest()
{
    ReceiveRequestHistoryModel model;
    QCOMPARE(model.maxId(), int64_t{0});

    model.setSnapshot(MakeSnapshot({MakeEntry(5, "1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2", 1000),
                                    MakeEntry(12, "bc1qar0srrr7xfkvy5l643lydnw9re59gtzzwf5mdq", 2000),
                                    MakeEntry(3, "1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2", 500)}));
    QCOMPARE(model.maxId(), int64_t{12});
}

void ReceiveRequestHistoryModelTests::deserializeTruncatedBlob()
{
    const auto good = MakeEntry(1, "1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2", 1000);
    const std::string good_blob = walletrequests::Encode(good);
    const std::string truncated = good_blob.substr(0, good_blob.size() / 2);
    const auto decoded = walletrequests::Decode({truncated, good_blob});
    QCOMPARE(decoded.entries.size(), std::size_t{1});
    QCOMPARE(decoded.entries[0].id, int64_t{1});
}

void ReceiveRequestHistoryModelTests::formatAmountBtcEdgeCases()
{
    QCOMPARE(ReceiveRequestHistoryModel::FormatAmountBtc(0), QString{});
    QCOMPARE(ReceiveRequestHistoryModel::FormatAmountBtc(-100), QString{});
    QVERIFY(!ReceiveRequestHistoryModel::FormatAmountBtc(2100000000000000).isEmpty());
    QCOMPARE(ReceiveRequestHistoryModel::FormatAmountBtc(1), QStringLiteral("0.00000001"));
    QCOMPARE(ReceiveRequestHistoryModel::FormatAmountBtc(100000000), QStringLiteral("1.00000000"));
}

void ReceiveRequestHistoryModelTests::deserializeQtWidgetsRecipientBlob()
{
    QtWidgetsRecentRequestEntry entry;
    entry.id = 5;
    entry.date = QDateTime::fromSecsSinceEpoch(1'700'000'005);
    entry.recipient.address = "1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2";
    entry.recipient.amount = 25000;
    entry.recipient.label = "v1label";
    entry.recipient.message = "v1msg";

    DataStream ss{};
    ss << entry;
    const std::string blob = ss.str();

    const auto decoded = walletrequests::Decode({blob});
    QCOMPARE(decoded.entries.size(), std::size_t{1});
    QCOMPARE(decoded.entries[0].id, int64_t{5});
    QCOMPARE(decoded.entries[0].recipient.address, std::string{"1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2"});
    QCOMPARE(decoded.entries[0].recipient.amount, CAmount{25000});
    QCOMPARE(decoded.entries[0].recipient.label, std::string{"v1label"});
    QCOMPARE(decoded.entries[0].recipient.message, std::string{"v1msg"});
    QCOMPARE(decoded.entries[0].recipient.noteSelf, std::string{});
    QCOMPARE(decoded.entries[0].date.toSecsSinceEpoch(), qint64{1'700'000'005});
}

#ifdef BITCOINQML_NO_TEST_MAIN
#include <test/qt_test_registry.h>
BITCOINQML_REGISTER_QT_TEST(ReceiveRequestHistoryModelTests)
#else
QTEST_MAIN(ReceiveRequestHistoryModelTests)
#endif
#include <test_receiverequesthistorymodel.moc>
