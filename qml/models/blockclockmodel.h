// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_BLOCKCLOCKMODEL_H
#define BITCOIN_QML_MODELS_BLOCKCLOCKMODEL_H

#include <qml/blockclocksnapshot.h>
#include <qml/guithread.h>
#include <qml/uiservices.h>
#include <atomic>
#include <functional>
#include <memory>

#include <QDateTime>
#include <QList>
#include <QObject>
#include <QTimer>
#include <QVariant>

class BlockClockHistory;

/**
 * Maintains block-clock time and history independently of its presentation.
 *
 * This model remains current while the dial is hidden. currentTimeFraction is
 * refreshed at minute boundaries and when a block arrives. It is separate
 * from blockTimeFractions so a clock tick only republishes the block history
 * when it changes.
 *
 * Fractions are in units of twelve hours from periodStart. currentTimeFraction
 * is in [0, 1]. blockTimeFractions covers blocks since the previous period
 * start, in [-1, 1]; timestamps past the period end are clamped to 1. The dial
 * shows [currentTimeFraction - 1, currentTimeFraction] and treats later
 * (miner-ahead) timestamps as the current time. An
 * empty blockTimeFractions list is valid: it means the active chain contains no
 * blocks timestamped in the last twelve hours, not that synchronization is
 * incomplete. Initial-sync state belongs to NodeModel.
 *
 * lastBlockAge is the seconds since the active tip's block time, or -1 before
 * the tip is known.
 *
 * History comes from a local notification cache. A callback only schedules
 * one pending GUI refresh. Native owns complete history snapshot and cleanup;
 * the GUI minute timer updates bounded scalar UI only. This model
 * never calls the node or chain interfaces.
 * Block updates wake the GUI even while the clock is hidden, without polling.
 */
class BlockClockModel : public QObject
{
    Q_OBJECT
    Q_PROPERTY(qint64 periodStart READ periodStart NOTIFY periodChanged)
    Q_PROPERTY(qreal currentTimeFraction READ currentTimeFraction NOTIFY currentTimeFractionChanged)
    Q_PROPERTY(QList<qreal> blockTimeFractions READ blockTimeFractions NOTIFY blockTimeFractionsChanged)
    Q_PROPERTY(QVariant blockSnapshot READ blockSnapshot NOTIFY blockSnapshotChanged)
    Q_PROPERTY(bool historyPending READ historyPending NOTIFY historyStateChanged)
    Q_PROPERTY(QString historyError READ historyError NOTIFY historyStateChanged)
    Q_PROPERTY(qint64 lastBlockAge READ lastBlockAge NOTIFY lastBlockAgeChanged)

public:
    static constexpr qint64 PERIOD_SECONDS{12 * 60 * 60};
    static constexpr int CLOCK_UPDATE_INTERVAL_MS{60 * 1000};
    using CurrentTimeProvider = std::function<QDateTime()>;

    BlockClockModel(std::shared_ptr<BlockClockHistory> history, UiServices& services, bool start_timer = true,
                    CurrentTimeProvider current_time_provider = {}, QObject* parent = nullptr);
    ~BlockClockModel() override;
    void close();

    qint64 periodStart() const { return m_period_start; }
    qreal currentTimeFraction() const { return m_current_time_fraction; }
    QList<qreal> blockTimeFractions() const { return m_snapshot ? m_snapshot->fractions : QList<qreal>{}; }
    QVariant blockSnapshot() const { return QVariant::fromValue(blockclock::WeakSnapshot{m_snapshot && m_snapshot->period == m_period_start ? m_snapshot : blockclock::Snapshot{}}); }
    bool historyPending() const { return m_pending; }
    QString historyError() const { return m_error; }
    qint64 lastBlockAge() const { return m_last_block_age; }
    bool timerActive() const { return m_clock_timer.isActive(); }

    /** Return the midnight/noon boundary containing @p current_time. */
    static qint64 PeriodStartFor(const QDateTime& current_time);

    /** Update the scalar clock position. Public to allow deterministic tests. */
    void updateCurrentTime(const QDateTime& current_time);

public Q_SLOTS:
    void stop();

    /** Set the active tip's block time, in Unix seconds. */
    void setTipTime(qint64 tip_time);

    /** Consume coalesced block notifications without querying the backend. */
    void refreshHistory();

Q_SIGNALS:
    void periodChanged();
    void currentTimeFractionChanged();
    void blockTimeFractionsChanged();
    void blockSnapshotChanged();
    void historyStateChanged();
    void lastBlockAgeChanged();

private:
    struct Native;
    void scheduleNextClockUpdate(const QDateTime& current_time);
    void publishHistory();
    void updateLastBlockAge(qint64 now);
    qreal fractionForTimestamp(qint64 timestamp) const;
    guithread::Post m_post;
    execution::SnapshotQuery<blockclock::Snapshot>::Post m_status_post;
    UiServices::CleanupValue m_cleanup_value;
    std::shared_ptr<Native> m_native;
    std::shared_ptr<execution::SnapshotQuery<blockclock::Snapshot>> m_query;
    blockclock::Snapshot m_snapshot;
    CurrentTimeProvider m_current_time_provider;
    QTimer m_clock_timer;
    qint64 m_period_start{0};
    quint64 m_revision{0};
    qreal m_current_time_fraction{0.0};
    qint64 m_current_time{0};
    qint64 m_tip_time{0};
    qint64 m_last_block_age{-1};
    bool m_stopped{false}, m_pending{false};
    QString m_error;

};

#endif // BITCOIN_QML_MODELS_BLOCKCLOCKMODEL_H
