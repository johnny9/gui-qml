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
}

void UiServices::close()
{
    if (std::exchange(m_closed, true)) return;
    if (m_callbacks.utility) m_callbacks.utility->close();
    Q_EMIT closed();
    if (m_callbacks.cleanup && m_callbacks.cleanup != m_callbacks.utility) {
        if (m_callbacks.utility) {
            m_callbacks.utility->whenDrained([cleanup = m_callbacks.cleanup] { cleanup->close(); });
        } else {
            m_callbacks.cleanup->close();
        }
    }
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
    auto wait_cleanup = [cleanup = m_callbacks.cleanup, utility = m_callbacks.utility, finish = std::move(finish)]() mutable {
        if (cleanup && cleanup != utility) {
            cleanup->close();
            cleanup->whenDrained(std::move(finish));
        } else {
            finish();
        }
    };
    if (m_callbacks.utility) m_callbacks.utility->whenDrained(std::move(wait_cleanup));
    else wait_cleanup();
}
