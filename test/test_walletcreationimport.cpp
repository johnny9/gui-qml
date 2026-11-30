// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/walletcreation.h>

#include <chainparams.h>
#include <script/descriptor.h>

#include <chain.h>
#include <test/mocks/feepreviewchain.h>
#include <test/qt_test_registry.h>
#include <QtTest/QtTest>

#include <QStringList>

#include <set>

namespace {

// BIP32 test vectors 1 and 2.
const QString XPUB{"xpub661MyMwAqRbcFtXgS5sYJABqqG9YLmC4Q1Rdap9gSE8NqtwybGhePY2gZ29ESFjqJoCu1Rupje8YtGqsefD265TMg7usUDFdp6W1EGMcet8"};
const QString XPUB2{"xpub661MyMwAqRbcFW31YEwpkMuc5THy2PSt5bDMsktWQcFF8syAmRUapSCGu8ED9W6oDMSgv6Zz8idoc4a6mr8BDzTJY47LJhkJ8UB7WEGuduB"};
const QString XPRV{"xprv9s21ZrQH143K3QTDL4LXw2F7HEK3wJUD2nW2nRk4stbPy6cq3jPPqjiChkVvvNKmPGJxWUtg6LnF5kejMRNNU3TGtRBeJgk33yuGBxrMPHi"};
// The same key with SLIP-132 versions.
const QString YPUB{"ypub6QqdH2c5z7967BioGSfAWFHM1EHzHPBZK7wrND3ZpEWFtzmCqvsD1bgpaE6pSAPkiSKhkuWPCJV6mZTSNMd2tK8xYTcJ48585pZecmSUzWp"};
const QString ZPUB{"zpub6jftahH18ngZxUuv6oSniLNrBCSSE1B4EEU59bwTCEt8x6aS6b2mdfLxbS4QS53g85SWWP6wexqeer516433gYpZQoJie2tcMYdJ1SYYYAL"};
const QString MULTISIG_ZPUB{"Zpub6vZyhw1ShkEwP45J3TumYQietzUhSMreYW7k4sCza1iYaH9LrzR3inCtQ91szWGaMYWVNy74YBE9n1gmPHBzq2wEFGR83SMcFGuAbGkfiwg"};
const QString TPUB{"tpubD6NzVbkrYhZ4XgiXtGrdW5XDAPFCL9h7we1vwNCpn8tGbBcgfVYjXyhWo4E1xkh56hjod1RhGjxbaTLV3X4FyWuejifB9jusQ46QzG87VKp"};
const QString VPUB{"vpub5SLqN2bLY4WeZJ9SmNJHsyzqVKreTXD4ZnPC22MugDNcjhKX5xNX9QiQWcE4SSRzVWyHWUihpKRT7hckDGNzVc69wSX2JPcfGeNiT5c2XZy"};
const QString ZPRV{"zprvAWgYBBk7JR8GjzqSzmunMCS7dAbwpYTCs1YUMDXqduMA5JFHZ3iX5s2UkAR6vBdcCYYa1S5o1fVLrKsrnpCQ4WpUd6aVUWP1bS2Yy5DoaKv"};
const QString PUBKEY{"0279be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798"};

QString WithChecksum(const QString& descriptor)
{
    return descriptor + "#" + QString::fromStdString(GetDescriptorChecksum(descriptor.toStdString()));
}

QString Desc(const QString& script, const QString& path)
{
    return QStringLiteral("%1(%2/%3)").arg(script, XPUB, path);
}

// The typed summary as the map the form used to read, so these cases
// compare against #1144's original expectations.
QVariantMap Describe(const QString& text, const QString& address_type = {})
{
    const auto summary = walletcreation::SummarizeWatchOnly(walletcreation::ParseWatchOnly(text, address_type));
    using Kind = walletcreation::WatchOnlyImport::Kind;
    if (summary.kind == Kind::Empty) return {{"status", "empty"}};
    QVariantMap result{{"kind", summary.kind == Kind::ExtendedKey ? "extendedKey" : summary.kind == Kind::Descriptors ? "descriptors" : "descriptorJson"}};
    if (!summary.valid) { result.insert("status", "invalid"); result.insert("error", summary.error); result.insert("errorLine", summary.error_line); return result; }
    result.insert("status", "valid"); result.insert("descriptorCount", summary.descriptor_count); result.insert("addressTypes", summary.address_types);
    result.insert("needsBirthDate", summary.needs_birth_date); result.insert("createdTime", summary.created_time); result.insert("needsAddressType", summary.needs_address_type);
    result.insert("warning", summary.warning); result.insert("rows", summary.rows); result.insert("importId", summary.import_id);
    if (summary.needs_address_type) {
        QVariantList options;
        for (const char* id : {"bech32", "bech32m", "p2sh-segwit", "legacy"}) options.append(QVariantMap{{"id", id}});
        result.insert("addressTypeOptions", options);
    }
    return result;
}

// Blocks up to tip, with chosen ones missing, and the maximum time up to each.
class StoredChain final : public FeePreviewChain
{
public:
    bool pruned{false}, assumed_valid{false};
    int tip{200};
    std::set<int> missing;
    int walked{0};
    std::optional<int> getHeight() override { return tip; }
    bool havePruned() override { return pruned; }
    bool hasAssumedValidChain() override { return assumed_valid; }
    bool haveBlockOnDisk(int height) override { ++walked; return height <= tip && !missing.contains(height); }
    uint256 getBlockHash(int height) override { return uint256{static_cast<uint8_t>(height)}; }
    bool findBlock(const uint256& hash, const interfaces::FoundBlock& block = {}) override
    {
        // Block times out of order: an earlier block can carry a later time.
        if (block.m_max_time) *block.m_max_time = 1'000'000 + 10 * int64_t{*hash.begin()};
        if (block.m_time) *block.m_time = 1'000'000;
        block.found = true;
        return true;
    }
};

} // namespace

class WalletCreationImportTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void blankTextIsEmpty();
    void plainKeyAsksForItsAddressType();
    void slip132KeysCarryTheirScriptType();
    void keyOriginKeepsFingerprintAndPath();
    void privateKeysAreRejected();
    void descriptorLinesTakeTheChainFromThePath();
    void onlySingleKeyDescriptorsAreAccepted();
    void linesNeedARangedDescriptor();
    void listDescriptorsOutputKeepsItsMetadata();
    void importDescriptorsArrayMarksUndatedEntries();
    void inactiveDescriptorsTakeTheChainFromThePath();
    void changeOnlyImportsAreRejected();
    void repeatsMustCoverTheEarlierRange();
    void rangesAreBoundedInTotal();
    void malformedJsonIsRejected();
    void rowsGroupReceiveAndChangeOfOneKey();
    void missingChangeIsExplained();
    void nowIsTheGivenChainTime();
    void historyStartsAfterTheNewestMissingBlock();
};

void WalletCreationImportTests::initTestCase()
{
    SelectParams(ChainType::MAIN);
}

void WalletCreationImportTests::blankTextIsEmpty()
{
    const walletcreation::WatchOnlyImport result{walletcreation::ParseWatchOnly(" \n\t ")};
    QCOMPARE(result.kind, walletcreation::WatchOnlyImport::Kind::Empty);
    QVERIFY(result.error.isEmpty());
    QCOMPARE(Describe({}).value("status").toString(), QStringLiteral("empty"));
}

void WalletCreationImportTests::plainKeyAsksForItsAddressType()
{
    const walletcreation::WatchOnlyImport waiting{walletcreation::ParseWatchOnly(" " + XPUB + "\n")};
    QCOMPARE(waiting.kind, walletcreation::WatchOnlyImport::Kind::ExtendedKey);
    QVERIFY(waiting.error.isEmpty());
    QVERIFY(waiting.needs_address_type);
    QVERIFY(waiting.requests.empty());

    QVariantMap description{Describe(XPUB)};
    QCOMPARE(description.value("status").toString(), QStringLiteral("valid"));
    QVERIFY(description.value("needsAddressType").toBool());
    QVERIFY(description.value("needsBirthDate").toBool());
    QStringList ids;
    for (const QVariant& option : description.value("addressTypeOptions").toList()) ids.append(option.toMap().value("id").toString());
    QCOMPARE(ids, (QStringList{"bech32", "bech32m", "p2sh-segwit", "legacy"}));

    const walletcreation::WatchOnlyImport taproot{walletcreation::ParseWatchOnly(XPUB, QStringLiteral("bech32m"))};
    QVERIFY(taproot.error.isEmpty());
    QCOMPARE(taproot.requests.size(), size_t{1});
    QCOMPARE(QString::fromStdString(taproot.requests[0].descriptor), WithChecksum(Desc("tr", "<0;1>/*")));
    QVERIFY(taproot.requests[0].active);
    QVERIFY(!taproot.requests[0].internal.has_value());
    QCOMPARE(taproot.undated, std::vector<size_t>{0});

    description = Describe(XPUB, QStringLiteral("bech32m"));
    QVERIFY(description.value("needsAddressType").toBool());
    QCOMPARE(description.value("descriptorCount").toInt(), 2);
    QCOMPARE(description.value("addressTypes").toStringList(), QStringList{QStringLiteral("Bech32m (Taproot)")});
    QVERIFY(!walletcreation::ParseWatchOnly(XPUB, QStringLiteral("p2wsh")).error.isEmpty());
}

void WalletCreationImportTests::slip132KeysCarryTheirScriptType()
{
    const walletcreation::WatchOnlyImport zpub{walletcreation::ParseWatchOnly(ZPUB)};
    QVERIFY(!zpub.needs_address_type);
    QCOMPARE(QString::fromStdString(zpub.requests[0].descriptor), WithChecksum(Desc("wpkh", "<0;1>/*")));
    const walletcreation::WatchOnlyImport ypub{walletcreation::ParseWatchOnly(YPUB, QStringLiteral("bech32m"))};
    QCOMPARE(QString::fromStdString(ypub.requests[0].descriptor), WithChecksum(Desc("sh(wpkh", "<0;1>/*") + ")"));

    QVERIFY(walletcreation::ParseWatchOnly(MULTISIG_ZPUB).error.contains("multisig"));
    QVERIFY(walletcreation::ParseWatchOnly("[d34db33f/48h/0h/0h/2h]" + XPUB).error.contains("multisig"));
    QVERIFY(walletcreation::ParseWatchOnly("[d34db33f/45'/0]" + XPUB, QStringLiteral("bech32")).error.contains("multisig"));
    QVERIFY(walletcreation::ParseWatchOnly(ZPRV).error.contains("private key"));
    QVERIFY(walletcreation::ParseWatchOnly(VPUB).error.contains("different network"));
    QVERIFY(walletcreation::ParseWatchOnly(TPUB).error.contains("different network"));

    SelectParams(ChainType::REGTEST);
    const walletcreation::WatchOnlyImport vpub{walletcreation::ParseWatchOnly(VPUB)};
    SelectParams(ChainType::MAIN);
    QVERIFY(vpub.error.isEmpty());
    QCOMPARE(QString::fromStdString(vpub.requests[0].descriptor),
             QStringLiteral("wpkh(%1/<0;1>/*)#").arg(TPUB) + QString::fromStdString(GetDescriptorChecksum(QStringLiteral("wpkh(%1/<0;1>/*)").arg(TPUB).toStdString())));
}

void WalletCreationImportTests::keyOriginKeepsFingerprintAndPath()
{
    const walletcreation::WatchOnlyImport taproot{walletcreation::ParseWatchOnly("[d34db33f/86h/0h/0h]" + XPUB)};
    QVERIFY(taproot.error.isEmpty());
    QVERIFY(!taproot.needs_address_type);
    QCOMPARE(QString::fromStdString(taproot.requests[0].descriptor),
             WithChecksum(QStringLiteral("tr([d34db33f/86h/0h/0h]%1/<0;1>/*)").arg(XPUB)));

    // The prefix wins over the path.
    const walletcreation::WatchOnlyImport zpub{walletcreation::ParseWatchOnly("[d34db33f/44'/0'/0']" + ZPUB)};
    QCOMPARE(QString::fromStdString(zpub.requests[0].descriptor),
             WithChecksum(QStringLiteral("wpkh([d34db33f/44'/0'/0']%1/<0;1>/*)").arg(XPUB)));
    QVERIFY(zpub.warning.contains("origin path says Base58 (Legacy)"));
    QCOMPARE(Describe("[d34db33f/44'/0'/0']" + ZPUB).value("warning").toString(), zpub.warning);
    QVERIFY(walletcreation::ParseWatchOnly("[d34db33f/84'/0'/0']" + ZPUB).warning.isEmpty());
    QVERIFY(taproot.warning.isEmpty());

    QVERIFY(walletcreation::ParseWatchOnly("[d34db33f/0h]" + XPUB).needs_address_type);

    QString mistyped{XPUB};
    mistyped[mistyped.size() - 1] = QLatin1Char{'9'};
    const walletcreation::WatchOnlyImport typo{walletcreation::ParseWatchOnly("[d34db33f/84h/0h/0h]" + mistyped)};
    QCOMPARE(typo.kind, walletcreation::WatchOnlyImport::Kind::ExtendedKey);
    QCOMPARE(typo.error, QStringLiteral("This extended public key is not valid."));
}

void WalletCreationImportTests::privateKeysAreRejected()
{
    QVERIFY(walletcreation::ParseWatchOnly(XPRV).error.contains("private key"));
    const QString descriptor{QStringLiteral("wpkh(%1/0/*)").arg(XPRV)};
    QVERIFY(walletcreation::ParseWatchOnly(descriptor).error.contains("private key"));
    QVERIFY(walletcreation::ParseWatchOnly(QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": true}])").arg(descriptor)).error.contains("private key"));
}

void WalletCreationImportTests::descriptorLinesTakeTheChainFromThePath()
{
    const QString checked{WithChecksum(Desc("pkh", "0/*"))};
    const walletcreation::WatchOnlyImport result{walletcreation::ParseWatchOnly(Desc("tr", "0/*") + "\n\n  " + Desc("tr", "1/*") + "  \n" + checked)};
    QVERIFY(result.error.isEmpty());
    QCOMPARE(result.kind, walletcreation::WatchOnlyImport::Kind::Descriptors);
    QCOMPARE(result.requests.size(), size_t{3});
    QCOMPARE(QString::fromStdString(result.requests[0].descriptor), WithChecksum(Desc("tr", "0/*")));
    QCOMPARE(QString::fromStdString(result.requests[2].descriptor), checked);
    QCOMPARE(result.requests[0].internal, std::optional<bool>{false});
    QCOMPARE(result.requests[1].internal, std::optional<bool>{true});
    QCOMPARE(result.requests[2].internal, std::optional<bool>{false});
    QVERIFY(std::ranges::all_of(result.requests, &wallet::ImportDescriptorRequest::active));
    QCOMPARE(result.undated, (std::vector<size_t>{0, 1, 2}));
    QCOMPARE(result.output_types, (std::vector<OutputType>{OutputType::BECH32M, OutputType::LEGACY}));

    QVERIFY(!walletcreation::ParseWatchOnly(Desc("wpkh", "0/*") + "#qqqqqqqq").error.isEmpty());
}

void WalletCreationImportTests::onlySingleKeyDescriptorsAreAccepted()
{
    const QStringList rejected{
        QStringLiteral("wsh(multi(1,%1/0/*,%2))").arg(XPUB, PUBKEY),
        QStringLiteral("tr(%1/0/*,pk(%2))").arg(XPUB, PUBKEY),
        QStringLiteral("wsh(pk(%1/0/*))").arg(XPUB),
        QStringLiteral("combo(%1/0/*)").arg(XPUB),
    };
    for (const QString& descriptor : rejected) {
        QVERIFY2(walletcreation::ParseWatchOnly(descriptor).error.contains("single-key"), qPrintable(descriptor));
    }
    QVERIFY(walletcreation::ParseWatchOnly(Desc("sh(wpkh", "0/*") + ")").error.isEmpty());
    QVERIFY(walletcreation::ParseWatchOnly(Desc("wpkh", "<0;1;2>/*")).error.contains("Only two paths"));
    QVERIFY(walletcreation::ParseWatchOnly(Desc("wpkh", "<0;1>/*")).error.isEmpty());

    const walletcreation::WatchOnlyImport second{walletcreation::ParseWatchOnly("\n\n" + Desc("wpkh", "0/*") + "\n" + rejected[0])};
    QVERIFY2(second.error.startsWith("Line 4: "), qPrintable(second.error));
    QCOMPARE(second.error_line, 3);
    QCOMPARE(Describe("\n\n" + Desc("wpkh", "0/*") + "\n" + rejected[0]).value("errorLine").toInt(), 3);
    QCOMPARE(walletcreation::ParseWatchOnly(QStringLiteral("not-a-key")).error, QStringLiteral("Enter descriptors, or an extended public key (xpub)."));
}

void WalletCreationImportTests::linesNeedARangedDescriptor()
{
    QVERIFY(walletcreation::ParseWatchOnly(Desc("wpkh", "0h/*")).error.contains("hardened"));
    QVERIFY(walletcreation::ParseWatchOnly(QStringLiteral("wpkh([d34db33f/84h/0h/0h]%1/0/*)").arg(XPUB)).error.isEmpty());
    QVERIFY(walletcreation::ParseWatchOnly(QStringLiteral("wpkh(%1)").arg(PUBKEY)).error.contains("ranged"));
    const walletcreation::WatchOnlyImport mixed{walletcreation::ParseWatchOnly(QStringLiteral("wpkh(%1)\n").arg(PUBKEY) + Desc("wpkh", "0/*"))};
    QVERIFY(mixed.error.isEmpty());
    QVERIFY(!mixed.requests[0].active);
    QVERIFY(!mixed.requests[0].internal.has_value());
}

void WalletCreationImportTests::listDescriptorsOutputKeepsItsMetadata()
{
    const QString json{QStringLiteral(R"({"wallet_name": "hot", "descriptors": [
        {"desc": "%1", "timestamp": 1700000000, "active": true, "internal": false, "range": [0, 999], "next": 5, "next_index": 5},
        {"desc": "%2", "timestamp": 1690000000, "active": true, "internal": true, "range": [0, 999], "next_index": 3},
        {"desc": "%3", "timestamp": 1600000000, "active": false, "range": [0, 1999]}
    ]})").arg(WithChecksum(Desc("wpkh", "0/*")), WithChecksum(Desc("wpkh", "1/*")), WithChecksum(Desc("tr", "0/*")))};

    const walletcreation::WatchOnlyImport result{walletcreation::ParseWatchOnly(json)};
    QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
    QCOMPARE(result.kind, walletcreation::WatchOnlyImport::Kind::DescriptorJson);
    QCOMPARE(result.requests.size(), size_t{3});
    QVERIFY(result.undated.empty());
    QCOMPARE(result.requests[0].timestamp, std::optional<int64_t>{1700000000});
    QCOMPARE(result.requests[0].next_index, std::optional<int64_t>{5});
    QCOMPARE(result.requests[1].internal, std::optional<bool>{true});
    QCOMPARE(result.requests[1].next_index, std::optional<int64_t>{3});
    QVERIFY(!result.requests[2].active);
    QCOMPARE(result.requests[2].range, (std::optional<std::pair<int64_t, int64_t>>{{0, 1999}}));

    const QVariantMap description{Describe(json)};
    QCOMPARE(description.value("kind").toString(), QStringLiteral("descriptorJson"));
    QVERIFY(!description.value("needsBirthDate").toBool());
    QCOMPARE(description.value("createdTime").toLongLong(), 1600000000);
    QCOMPARE(description.value("addressTypes").toStringList(),
             (QStringList{QStringLiteral("Bech32 (SegWit)"), QStringLiteral("Bech32m (Taproot)")}));
}

void WalletCreationImportTests::importDescriptorsArrayMarksUndatedEntries()
{
    const QString json{QStringLiteral(R"([{"desc": "%1", "timestamp": "now", "active": true, "range": 99},
                                           {"desc": "%2", "active": true}])")
                           .arg(Desc("wpkh", "0/*"), Desc("wpkh", "1/*"))};
    const walletcreation::WatchOnlyImport result{walletcreation::ParseWatchOnly(json)};
    QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
    QVERIFY(!result.requests[0].timestamp.has_value());
    QCOMPARE(result.requests[0].range, (std::optional<std::pair<int64_t, int64_t>>{{0, 99}}));
    QCOMPARE(QString::fromStdString(result.requests[1].descriptor), WithChecksum(Desc("wpkh", "1/*")));
    QCOMPARE(result.undated, std::vector<size_t>{1});
    QVERIFY(Describe(json).value("needsBirthDate").toBool());
}

void WalletCreationImportTests::inactiveDescriptorsTakeTheChainFromThePath()
{
    // listdescriptors after encrypting: new active descriptors, the old ones without "internal".
    const QString json{QStringLiteral(R"({"descriptors": [
        {"desc": "%1", "timestamp": 1700000000, "active": true, "internal": false, "range": [0, 999], "next_index": 0},
        {"desc": "%2", "timestamp": 1700000000, "active": true, "internal": true, "range": [0, 999], "next_index": 0},
        {"desc": "%3", "timestamp": 1690000000, "active": false, "range": [0, 1001], "next_index": 2},
        {"desc": "%4", "timestamp": 1690000000, "active": false, "range": [0, 1000], "next_index": 1}
    ]})").arg(WithChecksum(QStringLiteral("wpkh(%1/0/*)").arg(XPUB2)), WithChecksum(QStringLiteral("wpkh(%1/1/*)").arg(XPUB2)),
              WithChecksum(Desc("wpkh", "0/*")), WithChecksum(Desc("wpkh", "1/*")))};
    const QVariantMap description{Describe(json)};
    QCOMPARE(description.value("status").toString(), QStringLiteral("valid"));
    QVERIFY(description.value("warning").toString().isEmpty());
    const QVariantList rows = description.value("rows").toList();
    QCOMPARE(rows.size(), 2);
    QCOMPARE(rows[1].toMap().value("key").toString(), XPUB);
    QVERIFY(!rows[1].toMap().value("active").toBool());
    QVERIFY(rows[1].toMap().value("receive").toBool() && rows[1].toMap().value("change").toBool());

    // An explicit "internal" still wins.
    const QString marked{QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": true}, {"desc": "%2", "timestamp": 0, "internal": false}])")
                             .arg(Desc("wpkh", "0/*"), QStringLiteral("wpkh(%1/1/*)").arg(XPUB2))};
    const QVariantList marked_rows = Describe(marked).value("rows").toList();
    QCOMPARE(marked_rows.size(), 2);
    QVERIFY(marked_rows[1].toMap().value("receive").toBool() && !marked_rows[1].toMap().value("change").toBool());
}

void WalletCreationImportTests::changeOnlyImportsAreRejected()
{
    QVERIFY(walletcreation::ParseWatchOnly(Desc("wpkh", "1/*")).error.contains("all change descriptors"));
    QVERIFY(walletcreation::ParseWatchOnly(Desc("wpkh", "1/*") + "\n" + Desc("tr", "1/*")).error.contains("all change descriptors"));
    QVERIFY(walletcreation::ParseWatchOnly(Desc("wpkh", "1/*") + "\n" + QStringLiteral("wpkh(%1/*)").arg(XPUB)).error.isEmpty());
    const QString json{QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": true, "internal": true},
                                           {"desc": "%2", "timestamp": 0, "active": false, "internal": false}])")
                           .arg(Desc("wpkh", "1/*"), Desc("wpkh", "0/*"))};
    QVERIFY(walletcreation::ParseWatchOnly(json).error.contains("Only change descriptors are active"));
}

void WalletCreationImportTests::repeatsMustCoverTheEarlierRange()
{
    const QString desc{Desc("wpkh", "0/*")};
    const auto repeat = [&](const QString& first, const QString& second) {
        return walletcreation::ParseWatchOnly(QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": true%2}, {"desc": "%1", "timestamp": 0, "active": true%3}])")
                                                  .arg(desc, first, second)).error;
    };
    QVERIFY(repeat({}, {}).isEmpty());
    QVERIFY(repeat(R"(, "range": [0, 9])", R"(, "range": [0, 999])").isEmpty());
    // The first one set up keys to its next index plus the keypool.
    QVERIFY(repeat(R"(, "range": [0, 9], "next_index": 5)", R"(, "range": [0, 999])").contains("leaves out keys"));
    QVERIFY(repeat(R"(, "range": [0, 9], "next_index": 5)", R"(, "range": [0, 1004])").isEmpty());
    QVERIFY(repeat(R"(, "range": [0, 999])", R"(, "range": [0, 9])").contains("Descriptor 2 repeats"));
    QVERIFY(repeat(R"(, "range": [0, 999])", R"(, "range": [1, 999])").contains("leaves out keys"));
    QVERIFY(repeat(R"(, "range": [0, 1999])", {}).contains("leaves out keys"));
}

void WalletCreationImportTests::rangesAreBoundedInTotal()
{
    const QString json{QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": true, "range": [0, 600000]},
                                           {"desc": "%2", "timestamp": 0, "active": true, "range": [0, %3]}])")};
    QVERIFY(walletcreation::ParseWatchOnly(json.arg(Desc("wpkh", "0/*"), Desc("wpkh", "1/*")).arg(300000)).error.isEmpty());
    QVERIFY(walletcreation::ParseWatchOnly(json.arg(Desc("wpkh", "0/*"), Desc("wpkh", "1/*")).arg(400000)).error.contains("add up to 1000000"));
    // Both paths of a multipath descriptor count.
    QVERIFY(walletcreation::ParseWatchOnly(json.arg(Desc("wpkh", "<0;1>/*"), Desc("tr", "0/*")).arg(9)).error.contains("add up"));

    // A line without a range sets up the keypool.
    QStringList lines;
    for (int i = 2; i < 1001; ++i) lines.append(Desc("wpkh", QStringLiteral("%1/*").arg(i)));
    QVERIFY(walletcreation::ParseWatchOnly(lines.join('\n')).error.isEmpty());
    lines.append(Desc("wpkh", "0/*"));
    QVERIFY(walletcreation::ParseWatchOnly(lines.join('\n')).error.contains("1000000 keys or more"));
}

void WalletCreationImportTests::malformedJsonIsRejected()
{
    const QString desc{Desc("wpkh", "0/*")};
    const QList<std::pair<QString, QString>> cases{
        {QStringLiteral("[{"), QStringLiteral("not valid JSON")},
        {QStringLiteral("{}"), QStringLiteral("Expected a list")},
        {QStringLiteral("[]"), QStringLiteral("Expected a list")},
        {QStringLiteral(R"([{"timestamp": 0}])"), QStringLiteral("Descriptor 1 has no")},
        {QStringLiteral(R"([{"desc": "%1", "timestamp": -1, "active": true}])").arg(desc), QStringLiteral("invalid timestamp")},
        {QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": true, "range": [5, 1]}])").arg(desc), QStringLiteral("Descriptor 1: ")},
        {QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": true, "range": "all"}])").arg(desc), QStringLiteral("invalid range")},
        {QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": "yes"}])").arg(desc), QStringLiteral("wrong type")},
        {QStringLiteral(R"([{"desc": "%1", "timestamp": 0}])").arg(desc), QStringLiteral("None of these descriptors is active")},
        {QStringLiteral(R"j([{"desc": "wpkh(%1)", "timestamp": 0, "active": true}])j").arg(PUBKEY), QStringLiteral("only a ranged descriptor")},
        {QStringLiteral(R"j([{"desc": "wpkh(%1)", "timestamp": 0, "range": 5}, {"desc": "%2", "active": true}])j").arg(PUBKEY, desc), QStringLiteral("not ranged")},
        {QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": true, "internal": false}])").arg(Desc("wpkh", "<0;1>/*")), QStringLiteral("\"internal\"")},
        {QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": true, "label": "savings"}])").arg(desc), QStringLiteral("label")},
        {QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": true, "range": [0, 9], "next_index": 10}])").arg(desc), QStringLiteral("next index")},
        {QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": true, "range": [5, 9], "next_index": 4}])").arg(desc), QStringLiteral("next index")},
        {QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": true}])").arg(Desc("wpkh", "1h/*")), QStringLiteral("hardened")},
        {QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": true, "next_index": 5}])").arg(desc), QStringLiteral("no range")},
        {QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": true, "range": [2147000000, 2147483646]}])").arg(desc),
         QStringLiteral("ends after 999999")},
        {QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": true, "range": [5, 1000000]}])").arg(desc), QStringLiteral("too long")},
        {QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": true}, {"desc": "%2", "timestamp": 0, "active": false}])").arg(desc, WithChecksum(desc)),
         QStringLiteral("Descriptor 2 repeats")},
        {QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": true}, {"desc": "%2", "timestamp": 0, "active": true, "internal": true}])").arg(Desc("wpkh", "<0;1>/*"), desc),
         QStringLiteral("Descriptor 2 repeats")},
        {QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": true}, {"desc": "%2", "timestamp": 0}])").arg(Desc("wpkh", "0/*").replace(XPUB, "[d34db33f/84h]" + XPUB), Desc("wpkh", "0/*").replace(XPUB, "[d34db33f/84']" + XPUB)),
         QStringLiteral("Descriptor 2 repeats")},
    };
    for (const auto& [json, expected] : cases) {
        const QString error{walletcreation::ParseWatchOnly(json).error};
        QVERIFY2(error.contains(expected), qPrintable(json + " -> " + error));
    }
    const QString same_settings{QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": true}, {"desc": "%2", "timestamp": 5, "active": true, "internal": true}])")
                                    .arg(Desc("wpkh", "<0;1>/*"), Desc("wpkh", "1/*"))};
    QVERIFY(walletcreation::ParseWatchOnly(same_settings).error.isEmpty());
}

void WalletCreationImportTests::rowsGroupReceiveAndChangeOfOneKey()
{
    const QString origin{QStringLiteral("[d34db33f/84h/0h/0h]")};
    const QString json{QStringLiteral(R"([
        {"desc": "%1", "timestamp": 1700000000, "active": true, "internal": false},
        {"desc": "%2", "timestamp": 1690000000, "active": true, "internal": true},
        {"desc": "%3", "timestamp": 1600000000, "active": false}
    ])").arg(Desc("wpkh", "0/*").replace(XPUB, origin + XPUB), Desc("wpkh", "1/*").replace(XPUB, origin + XPUB), Desc("tr", "0/*"))};
    const QVariantList rows = Describe(json).value("rows").toList();
    QCOMPARE(rows.size(), 2);
    const QVariantMap segwit{rows[0].toMap()};
    QCOMPARE(segwit.value("addressType").toString(), QStringLiteral("Bech32 (SegWit)"));
    QCOMPARE(segwit.value("key").toString(), origin);
    QVERIFY(segwit.value("receive").toBool() && segwit.value("change").toBool());
    QVERIFY(segwit.value("active").toBool() && segwit.value("ranged").toBool());
    QCOMPARE(segwit.value("createdTime").toLongLong(), 1690000000);
    const QVariantMap taproot{rows[1].toMap()};
    QCOMPARE(taproot.value("key").toString(), XPUB);
    QVERIFY(taproot.value("receive").toBool() && !taproot.value("change").toBool());
    QVERIFY(!taproot.value("active").toBool());

    // Another key with the same origin is not the change of the first.
    const QString mismatched{Desc("wpkh", "0/*").replace(XPUB, origin + XPUB) + "\n" +
                             QStringLiteral("wpkh(%1%2/1/*)").arg(origin, XPUB2)};
    const QVariantList split = Describe(mismatched).value("rows").toList();
    QCOMPARE(split.size(), 2);
    QVERIFY(split[0].toMap().value("receive").toBool() && !split[0].toMap().value("change").toBool());
    QVERIFY(!split[1].toMap().value("receive").toBool() && split[1].toMap().value("change").toBool());

    // Only the last receive descriptor of a type gives out addresses.
    const QVariantList replaced = Describe(Desc("wpkh", "0/*") + "\n" + QStringLiteral("wpkh(%1/0/*)").arg(XPUB2) + "\n" +
                                                         Desc("wpkh", "1/*")).value("rows").toList();
    QCOMPARE(replaced.size(), 3);
    QVERIFY(!replaced[0].toMap().value("active").toBool() && replaced[0].toMap().value("receive").toBool());
    QVERIFY(replaced[1].toMap().value("active").toBool());
    QVERIFY(replaced[2].toMap().value("active").toBool() && replaced[2].toMap().value("change").toBool());

    // A later receive descriptor replaces only the receive branch of a multipath one.
    const QVariantList branch = Describe(Desc("wpkh", "<0;1>/*") + "\n" + QStringLiteral("wpkh(%1/0/*)").arg(XPUB2))
                                  .value("rows").toList();
    QCOMPARE(branch.size(), 3);
    QVERIFY(!branch[0].toMap().value("active").toBool() && branch[0].toMap().value("receive").toBool() &&
            !branch[0].toMap().value("change").toBool());
    QVERIFY(branch[1].toMap().value("active").toBool() && branch[1].toMap().value("change").toBool() &&
            !branch[1].toMap().value("receive").toBool());
    QCOMPARE(branch[1].toMap().value("key").toString(), XPUB);
    QVERIFY(branch[2].toMap().value("active").toBool() && branch[2].toMap().value("receive").toBool());

    const QVariantList lines = Describe(Desc("sh(wpkh", "<0;1>/*") + ")\n" + QStringLiteral("pkh(%1)").arg(PUBKEY))
                                 .value("rows").toList();
    QCOMPARE(lines.size(), 2);
    QVERIFY(lines[0].toMap().value("receive").toBool() && lines[0].toMap().value("change").toBool());
    QCOMPARE(lines[0].toMap().value("createdTime").toLongLong(), -1);
    QCOMPARE(lines[1].toMap().value("key").toString(), PUBKEY);
    QVERIFY(!lines[1].toMap().value("ranged").toBool());
}

void WalletCreationImportTests::missingChangeIsExplained()
{
    QVERIFY(Describe(Desc("wpkh", "<0;1>/*")).value("warning").toString().isEmpty());
    QVERIFY(Describe(Desc("wpkh", "0/*") + "\n" + Desc("wpkh", "1/*")).value("warning").toString().isEmpty());
    QVERIFY(Describe(Desc("wpkh", "0/*")).value("warning").toString().contains("Nothing here is for change"));
    const QString inactive_change{QStringLiteral(R"([{"desc": "%1", "timestamp": 0, "active": true}, {"desc": "%2", "timestamp": 0, "internal": true}])")
                                      .arg(Desc("wpkh", "0/*"), Desc("wpkh", "1/*"))};
    QVERIFY(Describe(inactive_change).value("warning").toString().contains("No change descriptor is active"));
}

void WalletCreationImportTests::historyStartsAfterTheNewestMissingBlock()
{
    StoredChain chain;
    const walletcreation::HistoryStart start{walletcreation::ChainHistoryStart(chain)};
    // A node that never pruned or loaded a snapshot has every block, and is not walked.
    QCOMPARE(start(), std::nullopt);
    QCOMPARE(chain.walked, 0);
    // A pruned node that still has every block.
    chain.pruned = true;
    QCOMPARE(start(), std::nullopt);
    // Pruned below block 100: the rescan must start after block 99's maximum
    // time, not its own time, less the window.
    for (int height = 0; height < 100; ++height) chain.missing.insert(height);
    QCOMPARE(start(), std::optional<int64_t>{1'000'000 + 990 + TIMESTAMP_WINDOW + 1});
    // A snapshot based at 149 lacks the blocks below its base that the
    // background sync has not reached, above blocks it already has.
    chain.pruned = false; chain.assumed_valid = true; chain.missing.clear();
    for (int height = 60; height < 150; ++height) chain.missing.insert(height);
    QCOMPARE(start(), std::optional<int64_t>{1'000'000 + 1490 + TIMESTAMP_WINDOW + 1});
}

void WalletCreationImportTests::nowIsTheGivenChainTime()
{
    std::vector<wallet::ImportDescriptorRequest> requests(3);
    requests[1].timestamp = 1'500'000'000;
    QCOMPARE(walletcreation::ResolveImportTimes(requests, 1'700'000'000), int64_t{1'500'000'000});
    QCOMPARE(requests[0].timestamp, std::optional<int64_t>{1'700'000'000});
    QCOMPARE(requests[2].timestamp, std::optional<int64_t>{1'700'000'000});
    std::vector<wallet::ImportDescriptorRequest> now_only(1);
    // Earlier than the wall clock, like a chain whose median time lags.
    QCOMPARE(walletcreation::ResolveImportTimes(now_only, 1'000), int64_t{1'000});
}

#include <test_walletcreationimport.moc>
BITCOINQML_REGISTER_QT_TEST(WalletCreationImportTests)
