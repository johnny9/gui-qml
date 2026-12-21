// Copyright (c) 2024-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_WALLETLISTMODEL_H
#define BITCOIN_QML_MODELS_WALLETLISTMODEL_H

#include <qml/asynctask.h>
#include <qml/executor.h>
#include <qml/guithread.h>

#include <QAbstractListModel>
#include <QHash>
#include <QPointer>
#include <QSet>
#include <QString>

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

class WalletModel;
Q_MOC_INCLUDE("qml/models/walletmodel.h")

namespace interfaces {
class Node;
}

class WalletListModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(bool walletDirLoaded READ walletDirLoaded NOTIFY walletDirLoadedChanged)
    Q_PROPERTY(QString readError READ readError NOTIFY stateChanged)
    Q_PROPERTY(bool fresh READ fresh NOTIFY stateChanged)

public:
    enum class LoadState {
        Closed    = 0,
        Open      = 1,
        Loading   = 2,
        LoadError = 3,
    };
    Q_ENUM(LoadState)
    enum class BackendAvailability { Uninitialized, Available, Disabled, Unavailable };
    Q_ENUM(BackendAvailability)

    WalletListModel(interfaces::Node& node, execution::Executor& executor, guithread::Post post = {}, QObject* parent = nullptr);
    ~WalletListModel() override;
    void close();
    void whenClosed(std::function<void()> done);
    bool updatePending() const { return !m_stopping && m_refresh_task.busy(); }
    QString readError() const { return m_error; }
    bool fresh() const;
    BackendAvailability backendAvailability() const { return m_availability; }

    enum Roles {
        NameRole = Qt::UserRole + 1,
        FormatRole,
        DisplayNameRole,
        LoadStateRole,
        ErrorMessageRole,
        BalanceRole,
        KeySchemeKindRole,
        WalletSectionRole,
        BalanceSatoshiRole,
        BalanceKnownRole,
        WalletIdRole,
        OpenWalletRole,
        OperationIdRole,
        RowErrorRole,
        //! The row's operation restores it from a backup.
        RestoringRole,
    };

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;
    bool walletDirLoaded() const { return m_wallet_dir_loaded; }

Q_SIGNALS:
    void walletListChanged(bool has_wallets);
    void walletDirLoadedChanged();
    void stateChanged();

public Q_SLOTS:
    void listWalletDir();
    void setWalletLoadState(const QString& name, LoadState state, const QString& error = {});
    void setDisplayUnit(int unit);
    void setWalletInfo(const QString& name, qint64 balance, int keySchemeKind, bool balanceKnown = true);
    void refreshDisplayNames();
    void refresh();
    void setBackendAvailability(BackendAvailability availability);
    void setOpenWallet(const QString& walletId, WalletModel* wallet);
    void setOperationId(const QString& walletId, const QString& operationId, bool restoring = false);

private:
    struct OpenWalletBinding {
        QPointer<WalletModel> wallet;
        const WalletModel* identity{nullptr};
        QMetaObject::Connection destroyed;
    };
    struct WalletInfo {
        qint64 balance{0};
        int scheme{-1};
        bool known{false};
    };
    struct RowOperation {
        QString id;
        bool restoring{false};
    };
    struct Row {
        QString name, format, display_name, balance_text, section, error, operation;
        bool from_wallet_dir{false}, balance_known{false}, restoring{false};
        qint64 balance{0};
        int key_scheme{-1};
        LoadState load_state{LoadState::Closed};
        const WalletModel* open_wallet{nullptr};
    };
    struct RefreshOutput {
        std::optional<std::vector<std::pair<std::string, std::string>>> directory;
        bool directory_failed{false};
        std::map<QString, QString> aliases;
    };

    void scheduleRefresh(bool read_directory);
    void rebuild(bool directory_changed, bool first_load = false);

    interfaces::Node& m_node;
    std::shared_ptr<execution::WorkerQueue> m_queue;
    execution::AsyncTask m_refresh_task;

    std::vector<std::pair<std::string, std::string>> m_directory;
    std::map<QString, WalletInfo> m_information;
    std::map<QString, RowOperation> m_operations;
    QHash<QString, OpenWalletBinding> m_open_wallets;
    QSet<QString> m_open, m_observed_external;
    std::optional<QString> m_loading, m_failed;
    QString m_row_error, m_error;
    std::map<QString, QString> m_aliases;
    std::vector<Row> m_rows;

    int m_unit{0};
    quint64 m_directory_generation{0};
    BackendAvailability m_availability{BackendAvailability::Available};
    bool m_wallet_dir_loaded{false};
    bool m_pending_directory{false};
    bool m_stopping{false};
    bool m_destroying{false};
};

#endif // BITCOIN_QML_MODELS_WALLETLISTMODEL_H
