// Copyright (c) 2011-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/peerlistmodel.h>
#include <qml/peercommandinterface.h>
#include <qml/peerstatsutil.h>
#include <interfaces/node.h>

#include <QMetaObject>
#include <QPointer>
#include <QTimer>

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace {
QString PresentText(const std::string& value, qsizetype limit = 512)
{
    return QString::fromUtf8(value.data(), qsizetype(std::min(value.size(), size_t(limit) * 4))).left(limit);
}

PeerSnapshot Present(const CNodeCombinedStats& stats, NodeClock::time_point now)
{
    PeerSnapshot result;
    result.rawAddress = QString::fromStdString(stats.nodeStats.addr.ToStringAddr());
    result.address = PresentText(stats.nodeStats.m_addr_name);
    result.addressLocal = PresentText(stats.nodeStats.addrLocal);
    result.type = PeerStatsUtil::ConnectionTypeToQString(stats.nodeStats.m_conn_type, /*prepend_direction=*/true);
    result.network = PeerStatsUtil::NetworkToQString(stats.nodeStats.m_network);
    result.transport = PeerStatsUtil::TransportToQString(stats.nodeStats.m_transport_type);
    result.sessionId = PresentText(stats.nodeStats.m_session_id, 128);
    result.version = QString::number(stats.nodeStats.nVersion);
    result.userAgent = PresentText(stats.nodeStats.cleanSubVer);
    result.services = PeerStatsUtil::FormatServicesStr(stats.nodeStateStats.their_services);
    result.transactionRelay = stats.nodeStateStats.m_relay_txs;
    result.addressRelay = stats.nodeStateStats.m_addr_relay_enabled;
    result.highBandwidth = PeerStatsUtil::FormatHighBandwidth(stats.nodeStats.m_bip152_highbandwidth_to, stats.nodeStats.m_bip152_highbandwidth_from);
    result.addressesProcessed = QString::number(stats.nodeStateStats.m_addr_processed);
    result.addressesRateLimited = QString::number(stats.nodeStateStats.m_addr_rate_limited);
    result.syncedHeaders = QString::number(stats.nodeStateStats.nSyncHeight);
    result.syncedBlocks = QString::number(stats.nodeStateStats.nCommonHeight);
    result.direction = QString::fromStdString(stats.nodeStats.fInbound ? "Inbound" : "Outbound");
    result.connectionDuration = PeerStatsUtil::FormatDurationStr(now - stats.nodeStats.m_connected);
    result.lastSend = PeerStatsUtil::FormatDurationStr(now - stats.nodeStats.m_last_send);
    result.lastReceived = PeerStatsUtil::FormatDurationStr(now - stats.nodeStats.m_last_recv);
    result.bytesSent = PeerStatsUtil::FormatBytes(stats.nodeStats.nSendBytes);
    result.bytesReceived = PeerStatsUtil::FormatBytes(stats.nodeStats.nRecvBytes);
    result.pingTime = PeerStatsUtil::FormatPingTime(stats.nodeStats.m_last_ping_time);
    result.pingMin = PeerStatsUtil::FormatPingTime(stats.nodeStats.m_min_ping_time);
    result.pingWait = PeerStatsUtil::FormatPingTime(stats.nodeStateStats.m_ping_wait);
    result.timeOffset = PeerStatsUtil::FormatTimeOffset(Ticks<std::chrono::seconds>(stats.nodeStateStats.time_offset));
    result.mappedAS = stats.nodeStats.m_mapped_as != 0 ? QString::number(stats.nodeStats.m_mapped_as) : QString{};
    result.permission = [&]() -> QString {
        if (stats.nodeStats.m_permission_flags == NetPermissionFlags::None) {
            return {};
        }
        QStringList permissions;
        for (const auto& permission : NetPermissions::ToStrings(stats.nodeStats.m_permission_flags)) {
            permissions.append(QString::fromStdString(permission));
        }
        return permissions.join(" & ");
    }();
    return result;
}

bool SamePeerRow(const PeerRow& a, const PeerRow& b)
{
    return a.node_id == b.node_id &&
           a.age_text == b.age_text &&
           a.direction_text == b.direction_text &&
           a.connection_type_text == b.connection_type_text &&
           a.record.raw.fNodeStateStatsAvailable == b.record.raw.fNodeStateStatsAvailable &&
           a.record.connection == b.record.connection &&
           a.record.snapshot == b.record.snapshot;
}
} // namespace

PeerListModel::PeerListModel(interfaces::Node& node, QObject* parent, bool backend_ready,
                             guithread::Post post, std::function<NodeClock::time_point()> clock,
                             std::shared_ptr<execution::WorkerQueue> node_queue,
                             execution::OffGuiDelete off_gui_delete)
    : QAbstractListModel(parent),
      m_node(node),
      m_clock(clock ? std::move(clock) : [] { return NodeClock::now(); }),
      m_off_gui_delete(std::move(off_gui_delete)),
      m_bridge(guithread::MakeGuiObject()),
      m_backend_ready(backend_ready)
{
    if (!post) {
        post = [bridge = m_bridge](std::function<void()> fn) {
            QMetaObject::invokeMethod(bridge.get(), std::move(fn), Qt::QueuedConnection);
        };
    }
    if (node_queue) {
        m_read_task = std::make_unique<execution::AsyncTask>(
            std::move(node_queue),
            [this] { if (!m_destroying) Q_EMIT stateChanged(); },
            guithread::ReliablePost(std::move(post)));
    }
    m_timer = new QTimer(this);
    m_timer->setInterval(250);
    connect(m_timer, &QTimer::timeout, this, &PeerListModel::refresh);
    refresh();
}

PeerListModel::~PeerListModel()
{
    m_destroying = true;
    close();
}

void PeerListModel::startAutoRefresh()
{
    if (m_stopping) return;
    m_auto_refresh_requested = true;
    if (m_backend_ready) m_timer->start();
}

void PeerListModel::stopAutoRefresh()
{
    m_auto_refresh_requested = false;
    m_timer->stop();
}

void PeerListModel::backendInitialized()
{
    if (m_stopping || m_backend_ready) return;
    m_backend_ready = true;
    refresh();
    if (m_auto_refresh_requested) m_timer->start();
}

void PeerListModel::beginShutdown() { close(); }

void PeerListModel::close()
{
    if (std::exchange(m_stopping, true)) return;
    if (m_timer) m_timer->stop();
    if (m_read_task) m_read_task->close();
    m_details.clear();
    m_rows.clear();
    if (!m_destroying) Q_EMIT commandsChanged();
}

void PeerListModel::setError(const QString& error)
{
    if (m_error == error) return;
    m_error = error;
    if (!m_destroying) Q_EMIT readErrorChanged();
}

void PeerListModel::refresh()
{
    if (!m_backend_ready || m_stopping || !m_read_task) return;
    auto node_ptr = &m_node;
    auto clock = m_clock;
    auto off_gui_delete = m_off_gui_delete;
    const bool accepted = m_read_task->refresh(
        [node_ptr, clock = std::move(clock), off_gui_delete = std::move(off_gui_delete)]() {
            interfaces::Node::NodesStats stats;
            if (!node_ptr->getNodesStats(stats)) throw std::runtime_error("Peer statistics unavailable");
            const auto now = clock();
            auto build = [&] {
                auto result = std::make_unique<std::vector<PeerRow>>();
                result->reserve(stats.size());
                for (auto& entry : stats) {
                    PeerRow row;
                    row.record.raw = {std::move(std::get<0>(entry)), std::move(std::get<2>(entry)), std::get<1>(entry)};
                    row.record.snapshot = Present(row.record.raw, now);
                    const auto& raw = row.record.raw.nodeStats;
                    const auto& view = row.record.snapshot;
                    row.node_id = qint64(raw.nodeid);
                    row.node_id_text = QString::number(row.node_id);
                    row.record.connection = {
                        QStringLiteral("%1/%2/%3").arg(row.node_id).arg(qint64(raw.m_connected.time_since_epoch().count()))
                            .arg(QString::fromStdString(raw.addr.ToStringAddrPort())),
                        raw.nodeid, raw.m_connected, raw.addr, view.sessionId, view.rawAddress, view.address, CSubNet{raw.addr}.IsValid()};
                    const auto age = now - raw.m_connected;
                    using namespace std::chrono_literals;
                    row.age_text = age >= 24h ? tr("%1 d").arg(age / 24h)
                        : age >= 1h ? tr("%1 h").arg(age / 1h)
                        : age >= 1min ? tr("%1 m").arg(age / 1min)
                        : tr("%1 s").arg(age / 1s);
                    row.direction_text = raw.fInbound ? tr("Inbound") : tr("Outbound");
                    row.connection_type_text = PeerStatsUtil::ConnectionTypeToQString(raw.m_conn_type, false);
                    result->push_back(std::move(row));
                }
                std::sort(result->begin(), result->end(), [](const PeerRow& a, const PeerRow& b) {
                    return a.node_id < b.node_id;
                });
                return result;
            };
            std::shared_ptr<std::vector<PeerRow>> group = off_gui_delete
                ? execution::DeleteOffGui<std::vector<PeerRow>>(off_gui_delete, build)
                : std::shared_ptr<std::vector<PeerRow>>{build()};
            if (!group) throw std::runtime_error("Peer inventory capacity unavailable");
            std::vector<std::shared_ptr<const PeerRow>> rows;
            rows.reserve(group->size());
            for (const auto& row : *group) rows.emplace_back(group, &row);
            return rows;
        },
        [this](std::vector<std::shared_ptr<const PeerRow>> rows) {
            if (m_stopping) return;
            const QPointer<PeerListModel> guard{this};
            setError({});
            if (!guard || m_stopping) return;
            applyRows(std::move(rows));
        },
        [this](std::exception_ptr error) {
            if (m_stopping) return;
            QString message = tr("Unable to refresh peer list.");
            try {
                if (error) std::rethrow_exception(error);
            } catch (const std::exception& e) {
                message = QString::fromUtf8(e.what()).left(512);
            } catch (...) {
            }
            setError(message);
        });
    if (!accepted) {
        setError(tr("Unable to refresh peer list."));
    }
}

void PeerListModel::applyRows(std::vector<std::shared_ptr<const PeerRow>> next)
{
    if (m_stopping) return;
    if (m_rows.size() == next.size() &&
        std::equal(m_rows.begin(), m_rows.end(), next.begin(), [](const auto& a, const auto& b) {
            return SamePeerRow(*a, *b);
        })) {
        return;
    }

    const QPointer<PeerListModel> guard{this};
    if (m_rows.empty() && !next.empty()) {
        beginInsertRows({}, 0, static_cast<int>(next.size()) - 1);
        if (!guard) return;
        m_rows = std::move(next);
        endInsertRows();
        if (guard && !m_stopping) Q_EMIT snapshotReady();
        return;
    }
    if (next.empty() && !m_rows.empty()) {
        std::vector<qint64> removed_ids;
        removed_ids.reserve(m_rows.size());
        for (const auto& row : m_rows) removed_ids.push_back(row->node_id);
        beginRemoveRows({}, 0, static_cast<int>(m_rows.size()) - 1);
        if (!guard) return;
        m_rows.clear();
        endRemoveRows();
        if (!guard || m_stopping) return;
        for (const qint64 id : removed_ids) {
            notifyDetails(id, true);
            if (!guard || m_stopping) return;
        }
        Q_EMIT snapshotReady();
        return;
    }

    // Both m_rows and next are sorted ascending by node_id.
    // Pass 1: remove disappeared rows in batched contiguous ranges.
    std::vector<std::pair<int, int>> remove_ranges;
    std::vector<qint64> removed_ids;
    {
        size_t i = 0, j = 0;
        while (i < m_rows.size()) {
            while (j < next.size() && next[j]->node_id < m_rows[i]->node_id) ++j;
            if (j < next.size() && next[j]->node_id == m_rows[i]->node_id) {
                ++i;
                ++j;
            } else {
                const int start = static_cast<int>(i);
                while (i < m_rows.size() && (j >= next.size() || m_rows[i]->node_id < next[j]->node_id)) {
                    removed_ids.push_back(m_rows[i]->node_id);
                    ++i;
                }
                remove_ranges.emplace_back(start, static_cast<int>(i) - 1);
            }
        }
    }
    for (auto it = remove_ranges.rbegin(); it != remove_ranges.rend(); ++it) {
        beginRemoveRows({}, it->first, it->second);
        if (!guard) return;
        m_rows.erase(m_rows.begin() + it->first, m_rows.begin() + it->second + 1);
        endRemoveRows();
        if (!guard || m_stopping) return;
    }

    // Pass 2: insert newly arrived rows in batched contiguous ranges and update changed rows.
    std::vector<std::pair<int, int>> changed_ranges;
    std::vector<qint64> updated_ids;
    {
        size_t i = 0, j = 0;
        while (j < next.size()) {
            if (i == m_rows.size() || next[j]->node_id < m_rows[i]->node_id) {
                const size_t j_start = j;
                while (j < next.size() && (i == m_rows.size() || next[j]->node_id < m_rows[i]->node_id)) ++j;
                const int count = static_cast<int>(j - j_start);
                const int pos = static_cast<int>(i);
                beginInsertRows({}, pos, pos + count - 1);
                if (!guard) return;
                m_rows.insert(m_rows.begin() + pos, next.begin() + static_cast<ptrdiff_t>(j_start),
                              next.begin() + static_cast<ptrdiff_t>(j));
                endInsertRows();
                if (!guard || m_stopping) return;
                i += static_cast<size_t>(count);
            } else {
                if (!SamePeerRow(*m_rows[i], *next[j])) {
                    m_rows[i] = next[j];
                    const int row = static_cast<int>(i);
                    if (!changed_ranges.empty() && changed_ranges.back().second + 1 == row) {
                        changed_ranges.back().second = row;
                    } else {
                        changed_ranges.emplace_back(row, row);
                    }
                    updated_ids.push_back(m_rows[i]->node_id);
                }
                ++i;
                ++j;
            }
        }
    }

    for (const auto& [first, last] : changed_ranges) {
        Q_EMIT dataChanged(index(first, 0), index(last, 0));
        if (!guard || m_stopping) return;
    }
    for (const qint64 id : removed_ids) {
        notifyDetails(id, true);
        if (!guard || m_stopping) return;
    }
    for (const qint64 id : updated_ids) {
        notifyDetails(id, false);
        if (!guard || m_stopping) return;
    }
    Q_EMIT snapshotReady();
}

int PeerListModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_rows.size());
}

int PeerListModel::rowForId(qint64 id) const
{
    const auto it = std::lower_bound(m_rows.begin(), m_rows.end(), id,
        [](const std::shared_ptr<const PeerRow>& row, qint64 target) { return row->node_id < target; });
    if (it == m_rows.end() || (*it)->node_id != id) return -1;
    return static_cast<int>(it - m_rows.begin());
}

std::shared_ptr<const PeerRow> PeerListModel::rowAt(int row) const
{
    if (row < 0 || row >= static_cast<int>(m_rows.size())) return {};
    return m_rows[static_cast<size_t>(row)];
}

std::shared_ptr<const PeerRow> PeerListModel::rowForIdPtr(qint64 id) const
{
    return rowAt(rowForId(id));
}

PeerCommandInterface* PeerListModel::commands() const
{
    return !m_stopping && m_commands_object ? m_commands : nullptr;
}

void PeerListModel::setCommands(PeerCommandInterface* commands)
{
    if (m_stopping || !commands || !commands->observerObject() || m_commands_object) return;
    disconnect(m_commands_change);
    disconnect(m_commands_destroyed);
    m_commands = commands;
    m_commands_object = commands->observerObject();
    m_commands_change = commands->observe(this, [this] { Q_EMIT commandsChanged(); });
    m_commands_destroyed = connect(m_commands_object, &QObject::destroyed, this, [this] {
        m_commands = nullptr;
        m_commands_object.clear();
        Q_EMIT commandsChanged();
    });
    Q_EMIT commandsChanged();
}

QVariant PeerListModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.parent().isValid()) return {};
    const auto row = rowAt(index.row());
    if (!row) return {};
    const auto& view = row->record.snapshot;
    switch (role) {
    case StatsRole: return QVariant::fromValue(PeerStatsHandle{row, &row->record.raw});
    case NetNodeId: return QVariant::fromValue(row->node_id);
    case Age: return row->age_text;
    case Address: return view.address;
    case Direction: return row->direction_text;
    case ConnectionType: return row->connection_type_text;
    case Network: return view.network;
    case Ping: return view.pingMin;
    case Sent: return view.bytesSent;
    case Received: return view.bytesReceived;
    case Subversion: return view.userAgent;
    case Transport: return view.transport;
    case ConnectionId: return row->record.connection.key;
    case NodeIdText: return row->node_id_text;
    default: return {};
    }
}

Qt::ItemFlags PeerListModel::flags(const QModelIndex& index) const
{
    return index.isValid() ? Qt::ItemIsEnabled | Qt::ItemIsSelectable : Qt::NoItemFlags;
}

QHash<int, QByteArray> PeerListModel::roleNames() const
{
    return {
        {StatsRole, "stats"},
        {NetNodeId, "nodeId"},
        {Age, "age"},
        {Address, "address"},
        {Direction, "direction"},
        {ConnectionType, "connectionType"},
        {Network, "network"},
        {Ping, "ping"},
        {Sent, "sent"},
        {Received, "received"},
        {Subversion, "subversion"},
        {Transport, "transport"},
        {ConnectionId, "connectionId"},
        {NodeIdText, "nodeIdText"},
    };
}

void PeerListModel::watchDetails(qint64 id, PeerDetailsObserver* details)
{
    if (m_stopping || !details || !details->observerObject()) return;
    m_details[id].insert(details);
    connect(details->observerObject(), &QObject::destroyed, this, [this, id, details] {
        auto found = m_details.find(id);
        if (found == m_details.end()) return;
        found->second.erase(details);
        if (found->second.empty()) m_details.erase(found);
    });
}

void PeerListModel::notifyDetails(qint64 id, bool removed)
{
    if (m_stopping) return;
    auto found = m_details.find(id);
    if (found == m_details.end()) return;
    std::shared_ptr<const PeerRow> row;
    if (!removed) {
        row = rowForIdPtr(id);
        if (!row) return;
    }
    std::vector<std::pair<PeerDetailsObserver*, QPointer<QObject>>> snapshot;
    snapshot.reserve(found->second.size());
    for (auto* observer : found->second) {
        if (observer && observer->observerObject()) {
            snapshot.emplace_back(observer, observer->observerObject());
        }
    }
    if (removed) m_details.erase(found);
    const QPointer<PeerListModel> guard{this};
    for (const auto& [observer, alive] : snapshot) {
        if (!alive) continue;
        if (removed) {
            observer->markDisconnected();
        } else {
            observer->update(row->record.snapshot, row->record.raw.fNodeStateStatsAvailable);
        }
        if (!guard || m_stopping) return;
    }
}
