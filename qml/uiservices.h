// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_UISERVICES_H
#define BITCOIN_QML_UISERVICES_H

#include <qml/execution.h>

#include <QObject>

#include <functional>
#include <memory>

namespace execution { class WorkerQueue; }

/** Background services for UI objects that QML creates, such as the
 * block clock dial and monospace output. The application owns one instance and
 * QML binds it as ApplicationModels.uiServices.
 *
 * close() ends the users' background work at shutdown: each user closes itself
 * when closed() is emitted, or immediately if it receives a closed instance.
 * Large buffers dropped onto the cleanup WorkerQueue drain before whenClosed()
 * fires.
 */
class UiServices : public QObject
{
    Q_OBJECT

public:
    struct Callbacks {
        // Runs a turn on the GUI thread.
        std::function<void(std::function<void()>)> post;
        // Runs background UI processing; closed when UiServices::close() runs.
        std::shared_ptr<execution::WorkerQueue> utility{};
        // Best-effort Pool queue for dropping large UI buffers off the GUI thread.
        // Defaults to `utility` when omitted.
        std::shared_ptr<execution::WorkerQueue> cleanup{};
    };

    explicit UiServices(Callbacks callbacks, QObject* parent = nullptr);

    const Callbacks& callbacks() const { return m_callbacks; }
    bool isClosed() const { return m_closed; }
    /** End all users' background work. Emits closed() once. */
    void close();

    /** Call done on receiver's thread once background work and off-GUI drops finish. */
    void whenClosed(QObject* receiver, std::function<void()> done);

Q_SIGNALS:
    void closed();

private:
    Callbacks m_callbacks;
    bool m_closed{false};
};

#endif // BITCOIN_QML_UISERVICES_H
