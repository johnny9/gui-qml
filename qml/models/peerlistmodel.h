// Copyright (c) 2011-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_PEERLISTMODEL_H
#define BITCOIN_QML_MODELS_PEERLISTMODEL_H

#include <qml/asynctask.h>
#include <qml/guithread.h>
#include <qml/models/peerrecord.h>
#include <qml/offguideleter.h>
#include <util/time.h>

#include <QAbstractListModel>
#include <QModelIndex>
#include <QPointer>
#include <QStringList>
#include <QVariant>

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <vector>

namespace interfaces {
class Node;
}
namespace execution {
class WorkerQueue;
}

QT_BEGIN_NAMESPACE
class QTimer;
QT_END_NAMESPACE
class PeerCommandInterface;

struct PeerRow {
    qint64 node_id{-1};
    QString age_text;
    QString direction_text;
    QString connection_type_text;
    QString node_id_text;
    PeerRecord record;
};

class PeerListModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(bool updatePending READ updatePending NOTIFY stateChanged)
    Q_PROPERTY(QString readError READ readError NOTIFY readErrorChanged)

public:
    explicit PeerListModel(interfaces::Node& node, QObject* parent, bool backend_ready = true,
                           guithread::Post post = {},
                           std::function<NodeClock::time_point()> clock = [] { return NodeClock::now(); },
                           std::shared_ptr<execution::WorkerQueue> node_queue = {},
                           execution::OffGuiDelete off_gui_delete = {});
    void backendInitialized();
    ~PeerListModel() override;

    Q_INVOKABLE void startAutoRefresh();
    Q_INVOKABLE void stopAutoRefresh();
    void beginShutdown();
    void close();

    bool updatePending() const { return m_read_task && m_read_task->busy(); }
    QString readError() const { return m_error; }
    bool readingAvailable() const { return !m_stopping; }

    int rowForId(qint64 id) const;
    std::shared_ptr<const PeerRow> rowAt(int row) const;
    std::shared_ptr<const PeerRow> rowForIdPtr(qint64 id) const;
    void watchDetails(qint64 id, PeerDetailsObserver* details);
    void setCommands(PeerCommandInterface* commands);
    PeerCommandInterface* commands() const;

    enum Role {
        StatsRole = Qt::UserRole,
        NetNodeId = Qt::UserRole + 1,
        Age,
        Address,
        Direction,
        ConnectionType,
        Network,
        Ping,
        Sent,
        Received,
        Subversion,
        Transport,
        ConnectionId,
        NodeIdText,
    };

    int rowCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;
    Qt::ItemFlags flags(const QModelIndex& index) const override;

public Q_SLOTS:
    void refresh();

Q_SIGNALS:
    void stateChanged();
    void readErrorChanged();
    void snapshotReady();
    void commandsChanged();

private:
    void applyRows(std::vector<std::shared_ptr<const PeerRow>> next);
    void setError(const QString& error);
    void notifyDetails(qint64 id, bool removed);

    interfaces::Node& m_node;
    std::function<NodeClock::time_point()> m_clock;
    execution::OffGuiDelete m_off_gui_delete;
    std::shared_ptr<QObject> m_bridge;
    std::unique_ptr<execution::AsyncTask> m_read_task;
    std::vector<std::shared_ptr<const PeerRow>> m_rows;
    std::map<qint64, std::set<PeerDetailsObserver*>> m_details;
    QTimer* m_timer{nullptr};
    QString m_error;
    bool m_backend_ready;
    bool m_auto_refresh_requested{false};
    bool m_stopping{false};
    bool m_destroying{false};
    PeerCommandInterface* m_commands{nullptr};
    QPointer<QObject> m_commands_object;
    QMetaObject::Connection m_commands_change, m_commands_destroyed;
};
#endif // BITCOIN_QML_MODELS_PEERLISTMODEL_H
