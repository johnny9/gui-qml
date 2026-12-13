// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/uiservices.h>

#include <qml/executor.h>

#include <QCoreApplication>
#include <QMetaObject>
#include <QPointer>

#include <utility>

UiServices::UiServices(Callbacks callbacks, QObject* parent)
    : QObject(parent), m_callbacks(std::move(callbacks))
{
    if (const auto cleanup = m_callbacks.cleanup ? m_callbacks.cleanup : m_callbacks.utility) {
        m_deleter = std::make_shared<execution::OffGuiDeleter>(cleanup);
    }
}

std::function<execution::SubmitResult(std::shared_ptr<execution::Task>)> UiServices::statusPost() const
{
    if (!m_callbacks.utility) return {};
    return [utility = m_callbacks.utility](std::shared_ptr<execution::Task> packet) {
        const bool accepted = utility->post([packet = std::move(packet)] {
            packet->execute();
            packet->deliver();
        });
        return execution::SubmitResult{accepted ? execution::Rejection::None : execution::Rejection::Transport};
    };
}

execution::OffGuiDelete UiServices::offGuiDelete() const
{
    if (!m_deleter) return {};
    return m_deleter->reserve();
}

void UiServices::close()
{
    if (std::exchange(m_closed, true)) return;
    if (m_callbacks.utility) m_callbacks.utility->close();
    Q_EMIT closed();
    if (m_deleter) {
        if (m_callbacks.utility) {
            m_callbacks.utility->whenDrained([deleter = m_deleter] { deleter->close({}); });
        } else {
            m_deleter->close({});
        }
    }
}

size_t UiServices::pendingDeletions() const
{
    return m_deleter ? m_deleter->pending() : 0;
}

void UiServices::whenClosed(QObject* receiver, std::function<void()> done)
{
    const QPointer<QObject> guard{receiver};
    auto finish = [app = QCoreApplication::instance(), guard, done = std::move(done)]() mutable {
        if (!app) return;
        QMetaObject::invokeMethod(app, [guard, done = std::move(done)] {
            if (guard) done();
        }, Qt::QueuedConnection);
    };
    auto wait_deleter = [deleter = m_deleter, finish = std::move(finish)]() mutable {
        if (deleter) deleter->close(std::move(finish));
        else finish();
    };
    if (m_closed && m_callbacks.utility) m_callbacks.utility->whenDrained(std::move(wait_deleter));
    else wait_deleter();
}
