// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/blockclockmodel.h>
#include <qml/models/blockclockhistory.h>

#include <algorithm>
#include <utility>

#include <QPointer>
#include <QTime>

BlockClockModel::BlockClockModel(std::shared_ptr<BlockClockHistory> history, bool start_timer,
                                 CurrentTimeProvider current_time_provider, guithread::Post post,
                                 QObject* parent)
    : QObject{parent},
      m_history{history ? std::move(history) : std::make_shared<BlockClockHistory>()},
      m_post{guithread::ReliablePost(std::move(post))},
      m_current_time_provider{std::move(current_time_provider)},
      m_clock_timer{this}
{
    if (!m_current_time_provider) m_current_time_provider = [] { return QDateTime::currentDateTime(); };
    m_clock_timer.setSingleShot(true);
    m_clock_timer.setTimerType(Qt::PreciseTimer);
    connect(&m_clock_timer, &QTimer::timeout, this, [this] {
        const QPointer<BlockClockModel> observer{this};
        const auto now = m_current_time_provider();
        updateCurrentTime(now);
        if (observer) observer->scheduleNextClockUpdate(now);
    });

    const auto now = m_current_time_provider();
    m_period_start = PeriodStartFor(now);
    m_current_time_fraction = fractionForTimestamp(now.toSecsSinceEpoch());
    m_history->setRetentionStart(m_period_start - PERIOD_SECONDS);

    const QPointer<BlockClockModel> observer{this};
    const auto wake = m_wake;
    const auto reliable_post = m_post;
    m_callback_id = m_history->installChangedCallback([wake, observer, reliable_post] {
        if (wake->closed.load() || wake->pending.exchange(true)) return;
        try {
            reliable_post([wake, observer] {
                wake->pending.store(false);
                if (!wake->closed.load() && observer) {
                    observer->updateCurrentTime(observer->m_current_time_provider());
                    if (observer && !observer->m_stopped) observer->refreshHistory();
                }
            });
        } catch (...) {
            wake->pending.store(false);
        }
    });
    refreshHistory();
    if (start_timer) scheduleNextClockUpdate(now);
}

BlockClockModel::~BlockClockModel() { close(); }

void BlockClockModel::stop()
{
    if (std::exchange(m_stopped, true)) return;
    m_wake->closed.store(true);
    m_clock_timer.stop();
    if (m_history) m_history->clearChangedCallback(std::exchange(m_callback_id, 0));
}

void BlockClockModel::close() { stop(); }

qint64 BlockClockModel::PeriodStartFor(const QDateTime& current_time)
{
    const qint64 seconds = current_time.time().msecsSinceStartOfDay() / 1000;
    return current_time.toSecsSinceEpoch() - seconds % PERIOD_SECONDS;
}

void BlockClockModel::updateCurrentTime(const QDateTime& now)
{
    if (m_stopped) return;
    const auto period = PeriodStartFor(now);
    const bool changed = period != m_period_start;
    if (changed) {
        m_period_start = period;
        if (m_history) m_history->setRetentionStart(period - PERIOD_SECONDS);
    }
    const auto fraction = fractionForTimestamp(now.toSecsSinceEpoch());
    const bool time_changed = !qFuzzyCompare(m_current_time_fraction + 1.0, fraction + 1.0);
    m_current_time_fraction = fraction;
    const QPointer<BlockClockModel> observer{this};
    if (changed) {
        refreshHistory();
        if (!observer || m_stopped) return;
        Q_EMIT periodChanged();
        if (!observer || m_stopped) return;
    }
    if (time_changed) Q_EMIT currentTimeFractionChanged();
}

void BlockClockModel::scheduleNextClockUpdate(const QDateTime& now)
{
    if (m_stopped) return;
    m_clock_timer.start(CLOCK_UPDATE_INTERVAL_MS - now.time().second() * 1000 - now.time().msec());
}

void BlockClockModel::refreshHistory()
{
    if (m_stopped || !m_history) return;
    if (auto snapshot = m_history->takeSnapshot()) {
        m_timestamps = std::move(*snapshot);
    }
    QList<qreal> fractions;
    const qint64 end = m_period_start + PERIOD_SECONDS;
    for (qint64 timestamp : m_timestamps) {
        if (timestamp >= m_period_start && timestamp < end) {
            fractions.append(qreal(timestamp - m_period_start) / PERIOD_SECONDS);
        }
    }
    std::sort(fractions.begin(), fractions.end());
    if (fractions == m_fractions) return;
    m_fractions = std::move(fractions);
    Q_EMIT blockTimeFractionsChanged();
}

qreal BlockClockModel::fractionForTimestamp(qint64 timestamp) const
{
    return !m_period_start ? 0.0 : std::clamp(qreal(timestamp - m_period_start) / PERIOD_SECONDS, 0.0, 1.0);
}
