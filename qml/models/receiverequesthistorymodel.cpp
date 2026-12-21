// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/receiverequesthistorymodel.h>

#include <qml/walletrequestdata.h>

#include <utility>

#include <QPointer>

ReceiveRequestHistoryModel::ReceiveRequestHistoryModel(QObject* parent)
    : QAbstractListModel(parent)
{
}

int ReceiveRequestHistoryModel::rowCount(const QModelIndex& parent) const
{
    if (parent.isValid()) return 0;
    return count();
}

int ReceiveRequestHistoryModel::count() const
{
    return m_snapshot ? static_cast<int>(m_snapshot->records.size()) : 0;
}

std::shared_ptr<const walletrequests::Snapshot> ReceiveRequestHistoryModel::setSnapshot(std::shared_ptr<const walletrequests::Snapshot> snapshot)
{
    if (snapshot == m_snapshot) return {};
    const QPointer<ReceiveRequestHistoryModel> observer{this};
    beginResetModel();
    if (!observer) return {};
    auto old = std::exchange(m_snapshot, std::move(snapshot));
    endResetModel();
    if (observer) Q_EMIT countChanged();
    return old;
}

std::shared_ptr<const walletrequests::Snapshot> ReceiveRequestHistoryModel::releaseSnapshot()
{
    return std::exchange(m_snapshot, {});
}

const walletrequests::Record* ReceiveRequestHistoryModel::preparedEntry(const QString& request_id) const
{
    if (!m_snapshot) return nullptr;
    bool valid{false};
    const auto id = request_id.toLongLong(&valid);
    return valid ? m_snapshot->find(id) : nullptr;
}

QString ReceiveRequestHistoryModel::firstRequestIdForAddress(const QString& address) const
{
    if (!m_snapshot) return {};
    const auto found = m_snapshot->by_address.find(address);
    if (found == m_snapshot->by_address.end() || found->second.empty()) return {};
    return m_snapshot->find(found->second.front())->display.id;
}

QVariant ReceiveRequestHistoryModel::data(const QModelIndex& index, int role) const
{
    if (!m_snapshot || !index.isValid() || index.row() < 0 || index.row() >= count()) {
        return {};
    }
    return dataForRecord(*m_snapshot->records[index.row()], role);
}

QVariant ReceiveRequestHistoryModel::dataForRecord(const walletrequests::Record& record, int role) const
{
    const auto& display = record.display;
    switch (role) {
    case IdRole: return display.id;
    case DateRole: return display.date;
    case DateIsoRole: return display.date_iso;
    case AddressRole: return display.address;
    case AddressShortRole: return display.address_short;
    case LabelRole: return display.label_preview;
    case MessageRole: return display.message_preview;
    case NoteSelfRole: return display.note_preview;
    case AmountSatRole: return QVariant::fromValue<qlonglong>(record.entry.recipient.amount);
    case AmountDisplayRole: return display.amount;
    case UriRole: return display.uri;
    }
    return {};
}

QVariantMap ReceiveRequestHistoryModel::recordMap(const walletrequests::Record& record) const
{
    QVariantMap result;
    const auto names = roleNames();
    for (auto it = names.cbegin(); it != names.cend(); ++it) result.insert(QString::fromLatin1(it.value()), dataForRecord(record, it.key()));
    result.insert(QStringLiteral("paymentReceived"), record.entry.payment_received);
    return result;
}

QHash<int, QByteArray> ReceiveRequestHistoryModel::roleNames() const
{
    return {
        {IdRole, "requestId"},
        {DateRole, "date"},
        {DateIsoRole, "dateIso"},
        {AddressRole, "address"},
        {AddressShortRole, "addressShort"},
        {LabelRole, "label"},
        {MessageRole, "message"},
        {NoteSelfRole, "noteSelf"},
        {AmountSatRole, "amountSat"},
        {AmountDisplayRole, "amountDisplay"},
        {UriRole, "uri"},
    };
}

QVariantList ReceiveRequestHistoryModel::matchingEntriesForAddress(const QString& address) const
{
    QVariantList matches;
    if (!m_snapshot || address.isEmpty()) return matches;
    const auto found = m_snapshot->by_address.find(address);
    if (found != m_snapshot->by_address.end()) {
        for (const auto id : found->second) matches.append(recordMap(*m_snapshot->find(id)));
    }
    return matches;
}

std::optional<QmlRecentRequestEntry> ReceiveRequestHistoryModel::entryById(const QString& request_id) const
{
    const auto* record = preparedEntry(request_id);
    return record ? std::optional{record->entry} : std::nullopt;
}

int64_t ReceiveRequestHistoryModel::maxId() const
{
    return m_snapshot ? m_snapshot->max_id : 0;
}

QString ReceiveRequestHistoryModel::FormatAmountBtc(CAmount amount_sats)
{
    return walletrequests::FormatAmountBtc(amount_sats);
}

QString ReceiveRequestHistoryModel::BuildBitcoinUri(const QString& address, CAmount amount_sats,
                                                    const QString& label, const QString& message)
{
    return walletrequests::BuildBitcoinUri(address, amount_sats, label, message);
}
