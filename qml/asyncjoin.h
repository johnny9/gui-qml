// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_ASYNCJOIN_H
#define BITCOIN_QML_ASYNCJOIN_H

#include <QCoreApplication>
#include <QMetaObject>
#include <QPointer>
#include <QThread>

#include <functional>
#include <thread>
#include <utility>
#include <vector>

namespace async_join_detail {
struct ThreadJoinList {
    int pending_joins{0};
    std::vector<std::pair<QPointer<QObject>, std::function<void()>>> drain_callbacks;

    void notifyIfDrained()
    {
        if (pending_joins) return;
        auto ready_callbacks = std::move(drain_callbacks);
        drain_callbacks.clear();
        for (auto& [receiver, done] : ready_callbacks) {
            if (receiver) QMetaObject::invokeMethod(receiver, std::move(done), Qt::QueuedConnection);
        }
    }
};

inline ThreadJoinList& GetJoinList()
{
    static ThreadJoinList manager;
    return manager;
}
}

inline void WaitForThreadJoins(QObject* receiver, std::function<void()> done)
{
    Q_ASSERT(QThread::currentThread() == QCoreApplication::instance()->thread());
    auto& manager = async_join_detail::GetJoinList();
    manager.drain_callbacks.emplace_back(receiver, std::move(done));
    manager.notifyIfDrained();
}

inline void JoinThreadAsync(std::function<void()> join, QObject* receiver, std::function<void()> done)
{
    Q_ASSERT(QThread::currentThread() == QCoreApplication::instance()->thread());
    ++async_join_detail::GetJoinList().pending_joins;
    std::thread([join = std::move(join), app = QCoreApplication::instance(),
                 receiver_guard = QPointer<QObject>{receiver}, done = std::move(done)]() mutable {
        join();
        QMetaObject::invokeMethod(app, [receiver_guard, done = std::move(done)] {
            --async_join_detail::GetJoinList().pending_joins;
            if (receiver_guard) done();
            async_join_detail::GetJoinList().notifyIfDrained();
        }, Qt::QueuedConnection);
    }).detach();
}

#endif // BITCOIN_QML_ASYNCJOIN_H
