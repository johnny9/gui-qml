// Copyright (c) 2023-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/peerlistproxymodel.h>
#include <qml/models/peerdetailsmodel.h>
#include <qml/models/peerlistmodel.h>

#include <algorithm>

namespace {
QString DirectionKey(const CNodeStats& stats)
{
    return stats.fInbound ? QStringLiteral("inbound") : QStringLiteral("outbound");
}

QString ConnectionTypeKey(ConnectionType type)
{
    switch (type) {
    case ConnectionType::INBOUND: return QStringLiteral("inbound");
    case ConnectionType::OUTBOUND_FULL_RELAY: return QStringLiteral("full-relay");
    case ConnectionType::MANUAL: return QStringLiteral("manual");
    case ConnectionType::FEELER: return QStringLiteral("feeler");
    case ConnectionType::BLOCK_RELAY: return QStringLiteral("block-relay");
    case ConnectionType::ADDR_FETCH: return QStringLiteral("address-fetch");
    case ConnectionType::PRIVATE_BROADCAST: return QStringLiteral("private-broadcast");
    }
    return {};
}

QString NetworkKey(Network network)
{
    switch (network) {
    case NET_UNROUTABLE: return QStringLiteral("unroutable");
    case NET_IPV4: return QStringLiteral("ipv4");
    case NET_IPV6: return QStringLiteral("ipv6");
    case NET_ONION: return QStringLiteral("onion");
    case NET_I2P: return QStringLiteral("i2p");
    case NET_CJDNS: return QStringLiteral("cjdns");
    case NET_INTERNAL: return QStringLiteral("internal");
    case NET_MAX: break;
    }
    return {};
}

QString TransportKey(TransportProtocolType transport)
{
    switch (transport) {
    case TransportProtocolType::DETECTING: return QStringLiteral("detecting");
    case TransportProtocolType::V1: return QStringLiteral("v1");
    case TransportProtocolType::V2: return QStringLiteral("v2");
    }
    return {};
}

QString RowRoleText(const PeerRow& row, int role)
{
    const auto& view = row.record.snapshot;
    switch (role) {
    case PeerListModel::NetNodeId: return row.node_id_text;
    case PeerListModel::Age: return row.age_text;
    case PeerListModel::Address: return view.address;
    case PeerListModel::Direction: return row.direction_text;
    case PeerListModel::ConnectionType: return row.connection_type_text;
    case PeerListModel::Network: return view.network;
    case PeerListModel::Ping: return view.pingMin;
    case PeerListModel::Sent: return view.bytesSent;
    case PeerListModel::Received: return view.bytesReceived;
    case PeerListModel::Subversion: return view.userAgent;
    case PeerListModel::Transport: return view.transport;
    case PeerListModel::ConnectionId: return row.record.connection.key;
    case PeerListModel::NodeIdText: return row.node_id_text;
    default: return {};
    }
}
} // namespace

PeerListProxyModel::PeerListProxyModel(QObject* parent)
    : QSortFilterProxyModel(parent),
      m_sort_role(PeerListModel::NetNodeId)
{
    setDynamicSortFilter(true);
    connect(this, &QAbstractItemModel::rowsInserted, this, &PeerListProxyModel::countChanged);
    connect(this, &QAbstractItemModel::rowsRemoved, this, &PeerListProxyModel::countChanged);
    connect(this, &QAbstractItemModel::modelReset, this, &PeerListProxyModel::countChanged);
}

PeerListProxyModel::~PeerListProxyModel()
{
    m_destroying = true;
    close();
}

void PeerListProxyModel::close()
{
    if (std::exchange(m_closed, true)) return;
    if (auto* source = sourceModel()) {
        disconnect(source, nullptr, this, nullptr);
    }
    m_details.clear();
    if (!m_destroying) Q_EMIT startClosed();
}

void PeerListProxyModel::setSourceModel(QAbstractItemModel* source)
{
    if (sourceModel() == source || m_closed) return;
    if (auto* previous = sourceModel()) {
        disconnect(previous, nullptr, this, nullptr);
    }
    m_details.clear();
    QSortFilterProxyModel::setSourceModel(source);
    if (auto* peer = qobject_cast<PeerListModel*>(source)) {
        connect(peer, &PeerListModel::snapshotReady, this, &PeerListProxyModel::snapshotReady);
    }
    if (!m_sort_by.isEmpty()) m_sort_role = roleNameToRole(m_sort_by);
    applySort();
    Q_EMIT countChanged();
    Q_EMIT snapshotReady();
}

int PeerListProxyModel::roleNameToRole(const QString& name) const
{
    const auto keys = roleNames().keys(name.toUtf8());
    return keys.empty() ? PeerListModel::NetNodeId : keys.front();
}

void PeerListProxyModel::applySort()
{
    sort(0, m_sort_ascending ? Qt::AscendingOrder : Qt::DescendingOrder);
}

bool PeerListProxyModel::filterAcceptsRow(int source_row, const QModelIndex& source_parent) const
{
    if (source_parent.isValid() || m_closed) return false;
    auto* source = qobject_cast<PeerListModel*>(sourceModel());
    if (!source) return true;
    const auto row = source->rowAt(source_row);
    if (!row) return false;
    const auto& stats = row->record.raw.nodeStats;
    if (!m_direction_filters.isEmpty() && !m_direction_filters.contains(DirectionKey(stats))) return false;
    if (!m_connection_type_filters.isEmpty() && !m_connection_type_filters.contains(ConnectionTypeKey(stats.m_conn_type))) return false;
    if (!m_network_filters.isEmpty() && !m_network_filters.contains(NetworkKey(stats.m_network))) return false;
    if (!m_transport_filters.isEmpty() && !m_transport_filters.contains(TransportKey(stats.m_transport_type))) return false;
    if (m_trimmed_search.isEmpty()) return true;
    if (!m_displayed_id_search.isEmpty()) return row->node_id_text == m_displayed_id_search;
    for (const int role : {PeerListModel::NetNodeId, PeerListModel::Address, PeerListModel::Direction,
                           PeerListModel::ConnectionType, PeerListModel::Network, PeerListModel::Transport,
                           PeerListModel::Subversion, PeerListModel::Sent, PeerListModel::Received}) {
        if (RowRoleText(*row, role).contains(m_trimmed_search, Qt::CaseInsensitive)) return true;
    }
    return false;
}

bool PeerListProxyModel::lessThan(const QModelIndex& left, const QModelIndex& right) const
{
    auto* source = qobject_cast<PeerListModel*>(sourceModel());
    if (!source) return QSortFilterProxyModel::lessThan(left, right);
    const auto lhs = source->rowAt(left.row());
    const auto rhs = source->rowAt(right.row());
    if (!lhs || !rhs) return false;
    const auto& a = lhs->record.raw.nodeStats;
    const auto& b = rhs->record.raw.nodeStats;
    const auto compare = [](const auto& x, const auto& y) { return x < y ? -1 : x > y ? 1 : 0; };
    int result{0};
    switch (m_sort_role) {
    case PeerListModel::NetNodeId: result = compare(a.nodeid, b.nodeid); break;
    case PeerListModel::Age: result = compare(b.m_connected, a.m_connected); break;
    case PeerListModel::Ping: result = compare(a.m_min_ping_time, b.m_min_ping_time); break;
    case PeerListModel::Sent: result = compare(a.nSendBytes, b.nSendBytes); break;
    case PeerListModel::Received: result = compare(a.nRecvBytes, b.nRecvBytes); break;
    default: result = QString::localeAwareCompare(RowRoleText(*lhs, m_sort_role), RowRoleText(*rhs, m_sort_role)); break;
    }
    if (result == 0) result = compare(a.nodeid, b.nodeid);
    return result < 0;
}

QVariant PeerListProxyModel::data(const QModelIndex& value, int role) const
{
    if (role == PeerListModel::StatsRole) return QVariant::fromValue(peerDetailsAt(value.row()));
    return QSortFilterProxyModel::data(value, role);
}

PeerDetailsModel* PeerListProxyModel::peerDetailsAt(int position) const
{
    if (m_closed || position < 0 || position >= rowCount()) return nullptr;
    auto* source = qobject_cast<PeerListModel*>(sourceModel());
    if (!source) return nullptr;
    const QModelIndex src_idx = mapToSource(index(position, 0));
    const auto row = source->rowAt(src_idx.row());
    if (!row) return nullptr;
    const auto id = row->record.connection.key;
    if (auto existing = m_details.value(id); existing && existing->connected()) return existing;
    auto* details = new PeerDetailsModel(PeerStatsHandle{row, &row->record.raw}, source);
    m_details.insert(id, details);
    connect(details, &PeerDetailsModel::disconnected, this, [this, id, details] {
        if (m_details.value(id) == details) m_details.remove(id);
        details->deleteLater();
    });
    connect(details, &QObject::destroyed, this, [this, id, details] {
        if (m_details.value(id) == details) m_details.remove(id);
    });
    return details;
}

int PeerListProxyModel::indexOfNodeId(qint64 id) const
{
    auto* source = qobject_cast<PeerListModel*>(sourceModel());
    if (!source) return -1;
    const int src_row = source->rowForId(id);
    if (src_row < 0) return -1;
    const QModelIndex proxy_idx = mapFromSource(source->index(src_row, 0));
    return proxy_idx.isValid() ? proxy_idx.row() : -1;
}

void PeerListProxyModel::setSortBy(const QString& value)
{
    if (m_sort_by == value || m_closed) return;
    m_sort_by = value;
    m_sort_role = roleNameToRole(value);
    invalidate();
    applySort();
    Q_EMIT sortByChanged(value);
    Q_EMIT snapshotReady();
}

void PeerListProxyModel::setSortAscending(bool value)
{
    if (m_sort_ascending == value || m_closed) return;
    m_sort_ascending = value;
    applySort();
    Q_EMIT sortAscendingChanged(value);
    Q_EMIT snapshotReady();
}

void PeerListProxyModel::setSearchText(const QString& value)
{
    if (m_search_text == value || m_closed) return;
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    beginFilterChange();
#endif
    m_search_text = value;
    m_trimmed_search = value.trimmed();
    m_displayed_id_search.clear();
    if (m_trimmed_search.startsWith(QLatin1Char('#'))) {
        const auto digits = m_trimmed_search.mid(1);
        const bool numeric = !digits.isEmpty() && std::all_of(digits.begin(), digits.end(), [](QChar ch) {
            return ch >= QLatin1Char('0') && ch <= QLatin1Char('9');
        });
        bool valid{false};
        const auto id = numeric ? digits.toLongLong(&valid) : -1;
        if (valid && id >= 0) m_displayed_id_search = QString::number(id);
    }
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
#else
    invalidateRowsFilter();
#endif
    Q_EMIT searchTextChanged(value);
    Q_EMIT snapshotReady();
}

void PeerListProxyModel::setDirectionFilters(const QStringList& value)
{
    if (m_direction_filters == value || m_closed) return;
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    beginFilterChange();
    m_direction_filters = value;
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
#else
    m_direction_filters = value;
    invalidateRowsFilter();
#endif
    Q_EMIT directionFiltersChanged(value);
    Q_EMIT snapshotReady();
}

void PeerListProxyModel::setConnectionTypeFilters(const QStringList& value)
{
    if (m_connection_type_filters == value || m_closed) return;
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    beginFilterChange();
    m_connection_type_filters = value;
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
#else
    m_connection_type_filters = value;
    invalidateRowsFilter();
#endif
    Q_EMIT connectionTypeFiltersChanged(value);
    Q_EMIT snapshotReady();
}

void PeerListProxyModel::setNetworkFilters(const QStringList& value)
{
    if (m_network_filters == value || m_closed) return;
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    beginFilterChange();
    m_network_filters = value;
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
#else
    m_network_filters = value;
    invalidateRowsFilter();
#endif
    Q_EMIT networkFiltersChanged(value);
    Q_EMIT snapshotReady();
}

void PeerListProxyModel::setTransportFilters(const QStringList& value)
{
    if (m_transport_filters == value || m_closed) return;
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    beginFilterChange();
    m_transport_filters = value;
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
#else
    m_transport_filters = value;
    invalidateRowsFilter();
#endif
    Q_EMIT transportFiltersChanged(value);
    Q_EMIT snapshotReady();
}
