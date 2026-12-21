// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_WALLETREQUESTDATA_H
#define BITCOIN_QML_WALLETREQUESTDATA_H

#include <qml/models/receiverequestentry.h>
#include <qml/walletopeningstate.h>

#include <addresstype.h>

#include <QSet>
#include <QString>

#include <map>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace walletrequests {
QString FormatAmountBtc(CAmount amount_sats);
QString BuildBitcoinUri(const QString& address, CAmount amount_sats, const QString& label, const QString& message);
struct Decoded {
    std::vector<QmlRecentRequestEntry> entries;
    size_t malformed{0};
};
std::optional<QmlRecentRequestEntry> DecodeOne(std::string_view blob);
Decoded Decode(const std::vector<std::string>& blobs);
std::string Encode(const QmlRecentRequestEntry& entry);

/** Immutable prepared values. Copies share Qt text storage and never copy or
 * decode serialized request strings on a GUI consumer. */
struct PreparedRequest {
    QString id, date, date_iso, address, address_short, address_type, label, message, note, amount, uri;
    // Bounded history/detail summaries, never editable persistence values.
    QString label_preview, message_preview, note_preview;
    int64_t numeric_id{0};
    uint64_t revision{0};
    CAmount amount_sats{0};
    QDateTime created;
    CTxDestination destination;
    bool payment_received{false};
};
struct Record {
    QmlRecentRequestEntry entry;
    uint64_t revision{0};
    CTxDestination destination;
    PreparedRequest display{};
};
void PrepareRecord(Record& record);
using SharedRecord = std::shared_ptr<const Record>;
using SharedRecords = std::map<int64_t, SharedRecord>;
/** Build one immutable row on Domain. Every later snapshot shares it until a
 * logical change replaces that row; serialized strings are never recopied by
 * preparing another UI of unchanged history. */
SharedRecord FreezeRecord(Record record);
/** Prepared on Domain. GUI lookups do not sort or rebuild an index. */
struct Snapshot {
    walletopening::Opening opening;
    uint64_t revision{0};
    std::vector<SharedRecord> records;
    std::map<int64_t, size_t> by_id;
    std::map<QString, std::vector<int64_t>> by_address;
    QSet<QString> addresses;
    std::map<QString, QString> labels;
    int64_t max_id{0};
    size_t malformed{0};
    const Record* find(int64_t id) const;
};
std::shared_ptr<const Snapshot> PrepareShared(walletopening::Opening opening, uint64_t revision,
    const SharedRecords& records, std::map<QString, QString> labels = {}, size_t malformed = 0);
std::shared_ptr<const Snapshot> Prepare(walletopening::Opening opening, uint64_t revision,
    const std::map<int64_t, Record>& records, std::map<QString, QString> labels = {}, size_t malformed = 0);
} // namespace walletrequests

#endif // BITCOIN_QML_WALLETREQUESTDATA_H
