// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_BLOCKCLOCKMODEL_H
#define BITCOIN_QML_MODELS_BLOCKCLOCKMODEL_H

#include <qml/guithread.h>

#include <atomic>
#include <functional>
#include <memory>

#include <QDateTime>
#include <QList>
#include <QObject>
#include <QTimer>

class BlockClockHistory;

/**
 * Maintains block-clock time and history independently of its UI.
 *
 * This model remains current while the dial is hidden. currentTimeFraction is
 * refreshed at minute boundaries and when a block arrives. It is separate
 * from blockTimeFractions so a clock tick never republishes the full block
 * history. Fractions are normalized to the current twelve-hour period and are
 * always in the range [0, 1]. An empty blockTimeFractions list is valid: it
 * means the active chain contains no blocks timestamped in the displayed
 * period, not that synchronization is incomplete. Initial-sync state belongs
 * to NodeModel.
 *
 * History comes from a local notification cache. A callback only coalesces
 * one pending GUI refresh. This model never calls the node or chain interfaces.
 */
class BlockClockModel : public QObject
{
    Q_OBJECT
    Q_PROPERTY(qint64 periodStart READ periodStart NOTIFY periodChanged)
    Q_PROPERTY(qreal currentTimeFraction READ currentTimeFraction NOTIFY currentTimeFractionChanged)
    Q_PROPERTY(QList<qreal> blockTimeFractions READ blockTimeFractions NOTIFY blockTimeFractionsChanged)

public:
    static constexpr qint64 PERIOD_SECONDS{12 * 60 * 60};
    static constexpr int CLOCK_UPDATE_INTERVAL_MS{60 * 1000};
    using CurrentTimeProvider = std::function<QDateTime()>;

    explicit BlockClockModel(std::shared_ptr<BlockClockHistory> history, bool start_timer = true,
                             CurrentTimeProvider current_time_provider = {}, guithread::Post post = {},
                             QObject* parent = nullptr);
    ~BlockClockModel() override;
    void close();

    qint64 periodStart() const { return m_period_start; }
    qreal currentTimeFraction() const { return m_current_time_fraction; }
    QList<qreal> blockTimeFractions() const { return m_fractions; }
    bool timerActive() const { return m_clock_timer.isActive(); }

    /** Return the midnight/noon boundary containing @p current_time. */
    static qint64 PeriodStartFor(const QDateTime& current_time);

    /** Update the scalar clock position. Public to allow deterministic tests. */
    void updateCurrentTime(const QDateTime& current_time);

public Q_SLOTS:
    void stop();

    /** Consume coalesced block notifications without querying the backend. */
    void refreshHistory();

Q_SIGNALS:
    void periodChanged();
    void currentTimeFractionChanged();
    void blockTimeFractionsChanged();

private:
    struct Wake {
        std::atomic_bool closed{false};
        std::atomic_bool pending{false};
    };

    void scheduleNextClockUpdate(const QDateTime& current_time);
    qreal fractionForTimestamp(qint64 timestamp) const;

    std::shared_ptr<BlockClockHistory> m_history;
    std::shared_ptr<Wake> m_wake{std::make_shared<Wake>()};
    guithread::Post m_post;
    CurrentTimeProvider m_current_time_provider;
    QTimer m_clock_timer;
    QList<qint64> m_timestamps;
    QList<qreal> m_fractions;
    quint64 m_callback_id{0};
    qint64 m_period_start{0};
    qreal m_current_time_fraction{0.0};
    bool m_stopped{false};
};

#endif // BITCOIN_QML_MODELS_BLOCKCLOCKMODEL_H
