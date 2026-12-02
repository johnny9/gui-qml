// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/initexecutor.h>
#include <qml/shutdowncoordinator.h>
#include <QPointer>

void ShutdownCoordinator::addBeforeInterruptTask(std::function<void(std::function<void()>)> begin)
{
    addTask(std::move(begin), true);
}

void ShutdownCoordinator::addAfterInterruptTask(std::function<void(std::function<void()>)> begin)
{
    addTask(std::move(begin), false);
}

void ShutdownCoordinator::addTask(std::function<void(std::function<void()>)> begin, bool before_interrupt)
{
    Q_ASSERT(!m_shutdown_requested);
    const QPointer<ShutdownCoordinator> observer{this};
    const auto completed = std::make_shared<bool>(false);
    auto& participants = before_interrupt ? m_before_interrupt_participants : m_after_interrupt_participants;
    participants.emplace_back([observer, completed, before_interrupt, begin = std::move(begin)] {
        begin([observer, completed, before_interrupt] {
            if (!observer) return;
            QMetaObject::invokeMethod(observer, [observer, completed, before_interrupt] {
                if (!observer) return;
                const bool draining = before_interrupt ? observer->m_draining_before_interrupt : observer->m_draining_after_interrupt;
                if (!draining || std::exchange(*completed, true)) return;
                observer->participantFinished(before_interrupt);
            }, Qt::QueuedConnection);
        });
    });
}

ShutdownCoordinator::ShutdownCoordinator(QmlInitExecutor& executor, QObject* parent)
    : QObject(parent), m_executor(executor)
{
    connect(&executor, &QmlInitExecutor::shutdownResult, this, [this] {
        setBusyReason({});
        setCanQuitAnyway(false);
        Q_EMIT finished();
    });
    connect(&executor, &QmlInitExecutor::interruptResult, this, &ShutdownCoordinator::drainAfterInterrupt);
}

void ShutdownCoordinator::setBusyReason(const QString& reason)
{
    if (m_busy_reason == reason) return;
    m_busy_reason = reason;
    Q_EMIT busyReasonChanged();
}

void ShutdownCoordinator::setCanQuitAnyway(bool allowed)
{
    if (m_can_quit_anyway == allowed) return;
    m_can_quit_anyway = allowed;
    Q_EMIT canQuitAnywayChanged();
}

void ShutdownCoordinator::refreshBusyReason()
{
    if (!m_shutdown_requested) return;
    const BusyStatus status = m_busy_status_provider ? m_busy_status_provider() : BusyStatus{};
    setBusyReason(status.reason);
    const bool waiting = m_shutdown_requested && !m_core_shutdown_started;
    setCanQuitAnyway(waiting && !m_quit_anyway_triggered && !m_cancel_hooks.empty() && status.cancelable && !status.reason.isEmpty());
}

void ShutdownCoordinator::quitAnyway()
{
    if (!m_shutdown_requested || m_quit_anyway_triggered) return;
    m_quit_anyway_triggered = true;
    setCanQuitAnyway(false);
    for (const auto& cancel_hook : m_cancel_hooks) {
        if (cancel_hook) cancel_hook();
    }
    refreshBusyReason();
}

void ShutdownCoordinator::requestShutdown()
{
    if (m_shutdown_requested) return;
    m_shutdown_requested = true;
    // Capture live busy state before stop hooks close UI admission.
    refreshBusyReason();
    for (const auto& cutoff_guard : m_stop_hooks) cutoff_guard();
    Q_EMIT shutdownStarted();
    m_pending_participants = m_before_interrupt_participants.size();
    if (m_pending_participants == 0) {
        refreshBusyReason();
        m_executor.interrupt();
        return;
    }
    m_draining_before_interrupt = true;
    refreshBusyReason();
    for (const auto& begin : m_before_interrupt_participants) begin();
}

void ShutdownCoordinator::drainAfterInterrupt()
{
    if (m_draining_after_interrupt) return;
    m_draining_after_interrupt = true;
    m_pending_participants = m_after_interrupt_participants.size();
    if (m_pending_participants == 0) {
        m_draining_after_interrupt = false;
        m_core_shutdown_started = true;
        setBusyReason({});
        setCanQuitAnyway(false);
        m_executor.shutdown();
        return;
    }
    refreshBusyReason();
    for (const auto& begin : m_after_interrupt_participants) begin();
}

void ShutdownCoordinator::participantFinished(bool before_interrupt)
{
    Q_ASSERT(m_pending_participants > 0);
    if (--m_pending_participants != 0) {
        refreshBusyReason();
        return;
    }
    if (before_interrupt) {
        m_draining_before_interrupt = false;
        refreshBusyReason();
        m_executor.interrupt();
    } else {
        m_draining_after_interrupt = false;
        m_core_shutdown_started = true;
        setBusyReason({});
        setCanQuitAnyway(false);
        m_executor.shutdown();
    }
}
