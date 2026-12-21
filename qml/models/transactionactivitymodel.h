// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_TRANSACTIONACTIVITYMODEL_H
#define BITCOIN_QML_MODELS_TRANSACTIONACTIVITYMODEL_H

#include <qml/asynctask.h>
#include <qml/models/transaction.h>
#include <qml/models/activitysnapshot.h>
#include <qml/models/activityreader.h>
#include <qml/walletopening.h>
#include <qml/models/transactionactivity.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <QAbstractListModel>
#include <QMap>
#include <QSet>
#include <QTimer>
#include <QVariantMap>

#include <optional>

class WalletModel;
class ActivityDetailModel;
Q_MOC_INCLUDE("qml/models/activitydetailmodel.h")
namespace walletrequests { struct Snapshot; }
namespace backup { struct FileGuard; }

/** Virtualized views read one bounded, already-prepared entry at a time. */
class ActivityValueListModel final : public QAbstractListModel
{
public:
    enum class Kind { Inputs, Outputs, Actions, Raw, EntryDocument };
    ActivityValueListModel(Kind kind, QObject* parent) : QAbstractListModel(parent), m_kind(kind) {}
    int rowCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override { return {{Qt::UserRole, m_kind == Kind::Raw ? "content" : "entry"}}; }
    void setSnapshot(std::shared_ptr<const activityview::Hold> snapshot, bool quiet = false);
private:
    std::shared_ptr<const QVariantList> values() const;
    std::shared_ptr<const QVariantList> valuesFor(const std::shared_ptr<const activityview::Hold>& snapshot) const;
    bool sameValues(const std::shared_ptr<const activityview::Hold>& next) const;
    Kind m_kind;
    quint64 m_revision{0};
    std::shared_ptr<const activityview::Hold> m_snapshot;
};

/** One row per wallet transaction or unpaid request. Actions belong to their
 * transaction and are never independently sorted, filtered or counted.
 *
 * This model owns the roles shared with its filter/export proxy.
 * activityType describes the transaction; each action has its own direction,
 * source, outputIndex (or inputs), amountSat, label and paymentRequests.
 */
class TransactionActivityModel : public QAbstractListModel, public activityview::Source
{
    Q_OBJECT
    Q_INTERFACES(activityview::Source)
    Q_PROPERTY(bool loading READ loading NOTIFY loadingChanged)
    Q_PROPERTY(bool initialLoading READ initialLoading NOTIFY loadingChanged)
    Q_PROPERTY(QString loadError READ loadError NOTIFY loadingChanged)
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    Q_PROPERTY(int transactionCount READ transactionCount NOTIFY countChanged)
    Q_PROPERTY(int requestCount READ requestCount NOTIFY countChanged)

public:
    enum ActivityType {
        Send = int(TransactionActivity::Type::Send),
        Receive = int(TransactionActivity::Type::Receive),
        Multiple = int(TransactionActivity::Type::Multiple),
        Consolidation = int(TransactionActivity::Type::Consolidation),
        Split = int(TransactionActivity::Type::Split),
        InternalTransfer = int(TransactionActivity::Type::InternalTransfer),
        Mined = int(TransactionActivity::Type::Mined),
        Other = int(TransactionActivity::Type::Other),
    };
    Q_ENUM(ActivityType)
    enum ActionDirection {
        SendAction = int(TransactionAction::Direction::Send),
        ReceiveAction = int(TransactionAction::Direction::Receive),
        InternalAction = int(TransactionAction::Direction::Internal),
    };
    Q_ENUM(ActionDirection)
    enum ActionSource { Output = int(TransactionAction::Source::Output), WalletInputs = int(TransactionAction::Source::WalletInputs) };
    Q_ENUM(ActionSource)
    enum Role {
        AddressRole = Qt::UserRole + 1,
        AmountRole,
        DateTimeRole,
        DepthRole,
        LabelRole,
        StatusRole,
        TypeRole,
        TxidRole,
        ReplacesTxidRole,
        ReplacedByTxidRole,
        TimestampRole,
        IsPendingRequestRole,
        RequestIdRole,
        NetAmountSatRole,
        IdRole = Qt::UserRole + 100,
        ActivityTypeRole,
        ActionsRole,
        ActionCountRole,
        WalletDebitSatRole,
        WalletCreditSatRole,
        FeeSatRole,
        FeeKnownRole,
        StatusKnownRole,
        IsPendingRole,
        IsInactiveRole,
        PaymentRequestsRole,
        HasPaymentRequestRole,
        SearchTextRole,
        BlocksToMaturityRole,
        CanBumpRole,
        PaymentRequestCountRole,
        PreviewLimitedRole,
    };

    struct Services {
        std::function<void(std::function<void()>)> post;
        std::function<void(std::chrono::milliseconds, std::function<void()>)> schedule_poll;
        std::function<void()> cancel_poll;
    };
    explicit TransactionActivityModel(WalletModel* wallet_model);
    TransactionActivityModel(WalletModel* wallet_model, Services services);
    ~TransactionActivityModel() override;
    bool loading() const { return m_loading; }
    bool initialLoading() const { return m_loading && !m_published; }
    bool refreshing() const { return m_loading && bool(m_published); }
    QString loadError() const { return m_load_error; }
    int rowCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;
    int count() const { return rowCount(); }
    int transactionCount() const { return m_transaction_count; }
    int requestCount() const { return m_request_count; }

    bool activityLoading() const override { return m_loading && (!m_published || !m_poll_only); }
    QString activityError() const override { return m_load_error; }
    int activityRowForId(const QString& id) const override {
        const auto it = std::lower_bound(
            m_items.begin(), m_items.end(), id,
            [](const activityview::Entry& entry, const QString& key) { return entry.id < key; });
        return (it != m_items.end() && it->id == id) ? static_cast<int>(it - m_items.begin()) : -1;
    }
    QList<QMetaObject::Connection> observeActivity(QObject* receiver, std::function<void()> changed) override {
        return {connect(this, &TransactionActivityModel::snapshotChanged, receiver, changed),
                connect(this, &TransactionActivityModel::loadingChanged, receiver, std::move(changed))};
    }
    std::shared_ptr<const activityview::Hold> preparedSnapshot() const override { return m_published; }
    std::shared_ptr<walletopening::Session> opening() const override { return m_opening; }
    Q_INVOKABLE QString paymentRequestUri(const QString& request_id) const;
    Q_INVOKABLE void reload();
    // Status reads are cached. A busy wallet never changes a row to failed.
    void refreshStatuses();
    //! A detail model for one view; ActivityDetailController owns it for QML.
    ActivityDetailModel* createDetailView(QObject* owner);
    void setDisplayUnit(int unit);
    void stop();
    void close();
    activityexport::Files activityFiles() const override;
    // Pure Domain snapshot shared by immutable activity consumers.
    static activityview::Row displayRow(const activityview::Row& row);

Q_SIGNALS:
    void loadingChanged();
    void snapshotChanged();
    void countChanged();

private:
    friend class ActivityDetailModel;
    using Record = activityreader::Record;
    using Row = QMap<int, QVariant>;

    void updateTransaction(const QString& txid, int change);
    using Work = activityreader::Work;
    using Snapshot = activityreader::Snapshot;
    struct DetailSource {
        std::shared_ptr<const Snapshot> core;
        std::shared_ptr<const walletrequests::Snapshot> requests;
    };
    void schedule();
    void startWork();
    void poll();
    void rebuildRows();
    static QHash<int, QByteArray> roles();
    static QString formatAmount(CAmount amount, bool receive, int display_unit);
    static std::pair<QString, Row> buildTransactionRow(const Record& record, const QMap<QString, QVariantList>& matches, int unit, QSet<QString>& fulfilled);
    static std::optional<std::pair<QString, Row>> buildRequestRow(const QVariantMap& request, int unit, const QSet<QString>& fulfilled);
    static void prepareDetails(activityview::Snapshot& view, QVariantMap details, int unit, const Row& original_row);
    static QVariantMap buildDetails(const QString& txid, const Row& row, const Snapshot& snapshot,
                                   const std::shared_ptr<const walletrequests::Snapshot>& requests, int unit, bool full);
    struct ProjectInput {
        std::shared_ptr<const Snapshot> core;
        std::shared_ptr<const activityview::Hold> previous;
        std::shared_ptr<const walletrequests::Snapshot> requests;
        walletopening::Opening opening;
        int unit{0};
        quint64 revision{0};
    };
    struct ActiveRun {
        Work work;
        quint64 snapshot_generation{0}, revision{0}, native_revision{0};
        bool poll_only{false};
    };
    static std::shared_ptr<const activityview::Snapshot> projectSnapshot(
        const ProjectInput& input, const std::atomic_bool& cancel);
    void launchProjection(ActiveRun run, std::shared_ptr<const Snapshot> core_result, bool skip_unchanged);
    void onReadDone(ActiveRun run, std::shared_ptr<const Snapshot> core_result);
    void onWorkFailed(const ActiveRun& run, QString error);
    void applySnapshot(std::shared_ptr<const activityview::Snapshot> view);
    void finishClose();
    void armPoll();

    WalletModel* const m_wallet_model;
    int m_display_unit{0};
    const std::shared_ptr<walletopening::Session> m_opening;
    Services m_services;
    const std::shared_ptr<backup::FileGuard> m_export_installs;
    std::unique_ptr<execution::AsyncTask> m_read_task;
    std::unique_ptr<execution::AsyncTask> m_project_task;
    std::shared_ptr<const Snapshot> m_core_state;
    activityreader::Revisions m_reader_revisions;
    quint64 m_snapshot_generation{0}, m_work_revision{0};
    std::shared_ptr<const activityview::Hold> m_published;
    std::vector<activityview::Entry> m_items;
    QTimer m_timer;
    int m_transaction_count{0}, m_request_count{0};
    Work m_pending;
    bool m_work_pending{false};
    bool m_scheduled{false}, m_stopped{false}, m_loading{false}, m_poll_only{false}, m_in_model_update{false};
    QString m_load_error;
};

#endif // BITCOIN_QML_MODELS_TRANSACTIONACTIVITYMODEL_H
