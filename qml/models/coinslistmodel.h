// Copyright (c) 2025-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_MODELS_COINSLISTMODEL_H
#define BITCOIN_QML_MODELS_COINSLISTMODEL_H

#include <interfaces/wallet.h>
#include <qml/asynctask.h>
#include <qml/guithread.h>
#include <qml/models/coinselection.h>
#include <qml/walletopening.h>
#include <QAbstractListModel>
#include <QDateTime>
#include <QStringList>
#include <QTimer>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <vector>

class WalletModel;

class CoinsListModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(int selectedCoinsCount READ selectedCoinsCount NOTIFY selectedCoinsCountChanged)
    Q_PROPERTY(int coinCount READ coinCount NOTIFY coinCountChanged)
    Q_PROPERTY(qint64 totalSelectedSatoshi READ totalSelectedSatoshi NOTIFY selectedCoinsCountChanged)
    Q_PROPERTY(qint64 totalSatoshi READ totalSatoshi NOTIFY coinCountChanged)
    Q_PROPERTY(qint64 lockedSatoshi READ lockedSatoshi NOTIFY coinCountChanged)
    Q_PROPERTY(QString searchText READ searchText WRITE setSearchText NOTIFY viewChanged)
    Q_PROPERTY(QString sortBy READ sortBy WRITE setSortBy NOTIFY viewChanged)
    Q_PROPERTY(bool sortDescending READ sortDescending WRITE setSortDescending NOTIFY viewChanged)
    Q_PROPERTY(QString filter READ filter WRITE setFilter NOTIFY viewChanged)
    Q_PROPERTY(QString groupBy READ groupBy WRITE setGroupBy NOTIFY viewChanged)
    Q_PROPERTY(qint64 availableMinAmount READ availableMinAmount NOTIFY coinCountChanged)
    Q_PROPERTY(qint64 availableMaxAmount READ availableMaxAmount NOTIFY coinCountChanged)
    Q_PROPERTY(qint64 minAmount READ minAmount WRITE setMinAmount NOTIFY viewChanged)
    Q_PROPERTY(qint64 maxAmount READ maxAmount WRITE setMaxAmount NOTIFY viewChanged)
    Q_PROPERTY(QString readError READ readError NOTIFY readErrorChanged)
    Q_PROPERTY(QString lockError READ lockError NOTIFY lockOperationChanged)
    Q_PROPERTY(bool lockPending READ lockPending NOTIFY lockOperationChanged)
    Q_PROPERTY(bool loading READ loading NOTIFY viewChanged)
    Q_PROPERTY(bool selectionPending READ selectionPending NOTIFY selectionSnapshotChanged)
    Q_PROPERTY(bool manualInputSelection READ manualInputSelection NOTIFY selectionSnapshotChanged)
    Q_PROPERTY(bool selectionNeedsRefresh READ selectionNeedsRefresh NOTIFY selectionSnapshotChanged)
    //! Why the last coin selected by id could not be selected, or empty.
    Q_PROPERTY(QString selectionError READ selectionError NOTIFY selectionSnapshotChanged)
    Q_PROPERTY(int markedCount READ markedCount NOTIFY marksChanged)
    //! Why the last mark change was refused or failed, or empty.
    Q_PROPERTY(QString markError READ markError NOTIFY marksChanged)
public:
    using Selection = std::set<COutPoint>;
    struct LockItemOutcome {
        enum class State { Changed, Failed, Unknown, NotAttempted, AlreadyLocked };
        QString coin_id;
        COutPoint outpoint;
        State state{State::NotAttempted};
    };
    struct LockOutcome {
        bool failed{false}, uncertain{false}, already_locked{false}, locked{false}, from_marks{false};
        size_t requested{0}, changed{0};
        std::vector<LockItemOutcome> items;
    };
    struct LockResult {
        std::optional<LockOutcome> outcome() const
        {
            std::lock_guard lock{m_mutex};
            return m_outcome;
        }
        void complete(LockOutcome value)
        {
            std::lock_guard lock{m_mutex};
            m_outcome = std::move(value);
        }
    private:
        mutable std::mutex m_mutex;
        std::optional<LockOutcome> m_outcome;
    };
    std::shared_ptr<const LockResult> lockOperation() const { return m_last_lock; }
    explicit CoinsListModel(WalletModel* parent = nullptr);
    ~CoinsListModel() override;
    void setOpening(std::shared_ptr<walletopening::Session> opening, guithread::Post post);
    void setFilterDebounceMs(int ms) { m_filter_debounce_ms = ms; }
    void close();
    void retryUpdates() {}
    QString readError() const { return m_read_error; }
    QString lockError() const { return m_lock_error; }
    bool lockPending() const { return !m_lock_queue.empty(); }
    bool loading() const;
    bool selectionPending() const { return lockPending(); }
    quint64 selectionVersion() const { return m_session ? m_session->revision() : 0; }
    QString selectionId() const { return QString::number(selectionVersion()); }
    bool manualInputSelection() const { return m_session && m_session->inputMode() == coinselection::InputMode::Manual; }
    bool selectionNeedsRefresh() const { return missingSelectedCoins() != 0; }
    int missingSelectedCoins() const { return m_session ? static_cast<int>(m_session->missing().size()) : 0; }
    int markedCount() const { return m_session && m_session->marks() ? static_cast<int>(m_session->marks()->size()) : 0; }
    QString markError() const { return m_mark_error; }
    QString selectionError() const { return m_selection_error; }
    std::shared_ptr<const Selection> selectionSnapshot() const { return m_session ? m_session->selection() : std::shared_ptr<const Selection>{}; }
    quint64 requestSelectionDelta(const COutPoint& outpoint, bool selected);
    quint64 requestReplaceSelection(std::shared_ptr<const Selection> selection);
    enum CoinsRoles { AddressRole = Qt::UserRole + 1, AmountRole, DateTimeRole, LabelRole,
        LockedRole, SelectedRole, AmountSatoshiRole, CoinIdRole, GroupRole, GroupFirstRole, GroupLastRole, MarkedRole };
    int rowCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;
    int lockedCoinsCount() const { return m_locked_count; }
    int selectedCoinsCount() const { return m_session && m_session->selection() ? static_cast<int>(m_session->selection()->size()) : 0; }
    int coinCount() const { return m_coin_count; }
    qint64 totalSelectedSatoshi() const { return m_selected_total; }
    qint64 totalSatoshi() const { return m_total; }
    qint64 lockedSatoshi() const { return m_locked_total; }
    QString searchText() const { return m_search; }
    QString sortBy() const { return m_sort; }
    bool sortDescending() const { return m_descending; }
    QString filter() const { return m_filter; }
    QString groupBy() const { return m_group; }
    qint64 availableMinAmount() const { return m_available_min; }
    qint64 availableMaxAmount() const { return m_available_max; }
    qint64 minAmount() const { return m_min_amount; }
    qint64 maxAmount() const { return m_max_amount; }
    void setSearchText(const QString& value);
    void setSortBy(const QString& value);
    void setSortDescending(bool value);
    void setFilter(const QString& value);
    void setGroupBy(const QString& value);
    void setMinAmount(qint64 value);
    void setMaxAmount(qint64 value);
    Q_INVOKABLE void update();
    Q_INVOKABLE void toggleCoinSelection(int index);
    Q_INVOKABLE bool toggleCoinSelectionById(const QString& coin_id);
    Q_INVOKABLE bool toggleMarkById(const QString& coin_id);
    Q_INVOKABLE bool clearMarks();
    Q_INVOKABLE bool lockMarkedCoins(bool locked);
    Q_INVOKABLE void beginSelection();
    Q_INVOKABLE void applySelection();
    Q_INVOKABLE void cancelSelection();
    Q_INVOKABLE bool setManualInputSelection(bool manual);
    // Start result only; lockPending/lockError and lockOperation own the outcome.
    Q_INVOKABLE bool setCoinsLocked(const QStringList& coin_ids, bool locked);
Q_SIGNALS:
    void selectedCoinsCountChanged();
    void coinCountChanged();
    void viewChanged();
    void readErrorChanged();
    void lockOperationChanged();
    void selectionSnapshotChanged();
    void marksChanged();
private:
    struct Coin;
    struct Controls;
    struct Inventory;
    struct View;
    struct PendingLock;
    struct LockRunner;
    struct Disposed;
    void cleanupValues();
    void setReadError(const QString& error);
    void requestInventoryRead();
    void startViewProjection(bool immediate);
    void launchViewProjection();
    void applyView(std::shared_ptr<const View> view);
    void startNextLock();
    void finishLock(quint64 id, LockOutcome outcome);
    void emitRoleChangesForDiff(const Selection& before, const Selection& after, int role);
    void refreshSelectedTotal();
    bool applySelectionAction(coinselection::Session::Action intent, std::optional<COutPoint> outpoint = {}, std::shared_ptr<const Selection> replacement = {});
    bool applyMark(std::optional<COutPoint> outpoint);
    //! Reports a refused mark change; returns false.
    bool refuseMark(bool clearing);
    bool lockCoins(const QStringList& ids, bool locked, bool marked);
    Controls currentControls() const;

    std::unique_ptr<execution::AsyncTask> m_inventory_task;
    std::unique_ptr<execution::AsyncTask> m_view_task;
    QTimer m_filter_timer;
    int m_filter_debounce_ms{150};
    std::deque<PendingLock> m_lock_queue;
    bool m_lock_active{false};
    bool m_read_after_locks{false};
    quint64 m_next_lock_id{0};
    std::shared_ptr<LockResult> m_last_lock;
    std::shared_ptr<Disposed> m_stopped;
    std::vector<std::shared_ptr<const Coin>> m_rows;
    std::unique_ptr<coinselection::Session> m_session;
    std::shared_ptr<const Inventory> m_inventory;
    std::shared_ptr<const View> m_published_view;
    std::shared_ptr<walletopening::Session> m_opening;
    guithread::Post m_post;
    WalletModel* m_wallet_model;
    bool m_stopping{false}, m_changing_rows{false}, m_descending{true};
    quint64 m_selection_handle{0};
    int m_coin_count{0}, m_locked_count{0};
    qint64 m_total{0}, m_locked_total{0}, m_selected_total{0}, m_available_min{0}, m_available_max{0};
    QString m_read_error, m_lock_error, m_mark_error, m_selection_error;
    QString m_search, m_sort{"date"}, m_filter{"all"}, m_group{"date"};
    qint64 m_min_amount{-1}, m_max_amount{-1};
};
#endif // BITCOIN_QML_MODELS_COINSLISTMODEL_H
