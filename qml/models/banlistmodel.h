// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_BANLISTMODEL_H
#define BITCOIN_QML_MODELS_BANLISTMODEL_H

#include <netaddress.h>
#include <qml/asynctask.h>
#include <qml/guithread.h>
#include <qml/offguideleter.h>

#include <QAbstractListModel>
#include <QString>

#include <memory>
#include <vector>

namespace interfaces { class Node; }
namespace execution { class WorkerQueue; }

struct BanRow {
    CSubNet subnet;
    QString address;
    QString ban_until;
};

class BanListModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    Q_PROPERTY(bool updatePending READ updatePending NOTIFY stateChanged)
    Q_PROPERTY(QString readError READ readError NOTIFY readErrorChanged)

public:
    enum class BanRoles {
        AddressRole = Qt::UserRole,
        BanUntilRole
    };

    explicit BanListModel(interfaces::Node& node, QObject* parent = nullptr, bool backend_ready = true,
                          guithread::Post post = {},
                          std::shared_ptr<execution::WorkerQueue> node_queue = {},
                          execution::OffGuiDelete off_gui_delete = {});
    ~BanListModel() override;
    void backendInitialized();

    int rowCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;
    Qt::ItemFlags flags(const QModelIndex& index) const override;

    int count() const { return rowCount(); }
    bool updatePending() const { return m_read_task && m_read_task->busy(); }
    QString readError() const { return m_error; }

    Q_INVOKABLE bool unbanAt(int row);
    void beginShutdown();
    void close();

public Q_SLOTS:
    void refresh();

Q_SIGNALS:
    void countChanged();
    void unbanFinished(bool success);
    void stateChanged();
    void readErrorChanged();

private:
    void applyRows(std::vector<std::shared_ptr<const BanRow>> next);
    void setError(const QString& error);

    interfaces::Node& m_node;
    execution::OffGuiDelete m_off_gui_delete;
    std::shared_ptr<QObject> m_bridge;
    std::unique_ptr<execution::AsyncTask> m_read_task;
    std::unique_ptr<execution::AsyncTask> m_unban_task;
    std::vector<std::shared_ptr<const BanRow>> m_rows;
    QString m_error;
    bool m_backend_ready;
    bool m_stopping{false};
    bool m_destroying{false};
};
#endif // BITCOIN_QML_MODELS_BANLISTMODEL_H
