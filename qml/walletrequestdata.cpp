// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/walletrequestdata.h>
#include <qml/bitcoinunits.h>

#include <QUrl>

#include <streams.h>

#include <algorithm>
#include <exception>
#include <new>
#include <span>
#include <utility>

namespace walletrequests {
QString FormatAmountBtc(CAmount amount_sats)
{
    if (amount_sats <= 0) return {};
    return QmlBitcoinUnits::format(QmlBitcoinUnits::Unit::BTC, amount_sats, false,
                                   QmlBitcoinUnits::SeparatorStyle::NEVER);
}

QString BuildBitcoinUri(const QString& address, CAmount amount_sats,
                                                    const QString& label, const QString& message)
{
    if (address.isEmpty()) return {};

    QString result = QStringLiteral("bitcoin:") + address;

    QStringList params;
    if (amount_sats > 0) {
        const QString amount_str = walletrequests::FormatAmountBtc(amount_sats);
        if (!amount_str.isEmpty()) {
            params << QStringLiteral("amount=") + amount_str;
        }
    }
    if (!label.isEmpty()) {
        params << QStringLiteral("label=") + QString::fromUtf8(QUrl::toPercentEncoding(label));
    }
    if (!message.isEmpty()) {
        params << QStringLiteral("message=") + QString::fromUtf8(QUrl::toPercentEncoding(message));
    }
    if (!params.isEmpty()) {
        result += QStringLiteral("?") + params.join(QLatin1Char('&'));
    }
    return result;
}

std::optional<QmlRecentRequestEntry> DecodeOne(std::string_view blob)
{
    try {
        SpanReader stream{std::as_bytes(std::span{blob.data(), blob.size()})};
        QmlRecentRequestEntry entry;
        stream >> entry;
        if (!stream.empty()) {
            stream >> entry.recipient.noteSelf;
            if (!stream.empty()) stream >> entry.payment_received;
        }
        return entry;
    } catch (const std::bad_alloc&) {
        throw; // Resource exhaustion is not evidence of corrupt wallet data.
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

Decoded Decode(const std::vector<std::string>& blobs)
{
    Decoded result;
    result.entries.reserve(blobs.size());
    for (const auto& blob : blobs) {
        if (auto entry = DecodeOne(blob)) result.entries.push_back(std::move(*entry));
        else ++result.malformed;
    }
    return result;
}

std::string Encode(const QmlRecentRequestEntry& entry)
{
    DataStream stream{};
    stream << entry;
    if (!entry.recipient.noteSelf.empty() || entry.payment_received) {
        stream << entry.recipient.noteSelf;
        if (entry.payment_received) stream << entry.payment_received;
    }
    return stream.str();
}

const Record* Snapshot::find(int64_t id) const
{
    const auto found = by_id.find(id);
    return found == by_id.end() ? nullptr : records.at(found->second).get();
}

void PrepareRecord(Record& record)
{
    const auto& entry = record.entry;
    PreparedRequest display;
    display.numeric_id = entry.id; display.revision = record.revision;
    display.amount_sats = entry.recipient.amount; display.created = entry.date;
    display.destination = record.destination; display.payment_received = entry.payment_received;
    display.id = QString::number(entry.id);
    display.date = entry.date.toLocalTime().toString(Qt::TextDate);
    display.date_iso = entry.date.toUTC().toString(Qt::ISODate);
    display.address = QString::fromStdString(entry.recipient.address);
    if (std::holds_alternative<PKHash>(record.destination)) display.address_type = QStringLiteral("legacy");
    else if (std::holds_alternative<ScriptHash>(record.destination)) display.address_type = QStringLiteral("p2sh-segwit");
    else if (std::holds_alternative<WitnessV0KeyHash>(record.destination) || std::holds_alternative<WitnessV0ScriptHash>(record.destination)) display.address_type = QStringLiteral("bech32");
    else if (std::holds_alternative<WitnessV1Taproot>(record.destination)) display.address_type = QStringLiteral("bech32m");
    const auto& address = display.address;
    display.address_short = address.size() <= 16 ? address : address.left(8) + QStringLiteral("…") + address.right(6);
    display.label = QString::fromStdString(entry.recipient.label);
    display.message = QString::fromStdString(entry.recipient.message);
    display.note = QString::fromStdString(entry.recipient.noteSelf);
    const auto preview = [](const QString& text) {
        return text.size() <= 512 ? text : QString{text.first(512) + QStringLiteral("…")};
    };
    display.label_preview = preview(display.label);
    display.message_preview = preview(display.message);
    display.note_preview = preview(display.note);
    display.amount = FormatAmountBtc(entry.recipient.amount);
    // History rows retain source fields only. Encode a URI for a selected
    // editor/action on Domain, rather than for every historical row.
    record.display = std::move(display);
}

SharedRecord FreezeRecord(Record record)
{
    PrepareRecord(record);
    return std::make_shared<const Record>(std::move(record));
}

std::shared_ptr<const Snapshot> PrepareShared(walletopening::Opening opening, uint64_t revision,
    const SharedRecords& records, std::map<QString, QString> labels, size_t malformed)
{
    auto snapshot = std::make_shared<Snapshot>();
    snapshot->opening = std::move(opening);
    snapshot->revision = revision;
    snapshot->malformed = malformed;
    snapshot->labels = std::move(labels);
    snapshot->records.reserve(records.size());
    for (const auto& [id, record] : records) {
        snapshot->max_id = std::max(snapshot->max_id, id);
        snapshot->records.push_back(record);
    }
    std::sort(snapshot->records.begin(), snapshot->records.end(), [](const SharedRecord& a, const SharedRecord& b) {
        if (a->entry.date != b->entry.date) return a->entry.date > b->entry.date;
        return a->entry.id > b->entry.id;
    });
    for (size_t row = 0; row < snapshot->records.size(); ++row) {
        const auto& record = snapshot->records[row];
        snapshot->by_id.emplace(record->entry.id, row);
        snapshot->by_address[record->display.address].push_back(record->entry.id);
        snapshot->addresses.insert(record->display.address);
    }
    return snapshot;
}

std::shared_ptr<const Snapshot> Prepare(walletopening::Opening opening, uint64_t revision,
    const std::map<int64_t, Record>& records, std::map<QString, QString> labels, size_t malformed)
{
    SharedRecords shared;
    for (const auto& [id, record] : records) shared.emplace(id, FreezeRecord(record));
    return PrepareShared(std::move(opening), revision, shared, std::move(labels), malformed);
}
} // namespace walletrequests
