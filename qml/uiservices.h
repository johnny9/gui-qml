// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_UISERVICES_H
#define BITCOIN_QML_UISERVICES_H

#include <qml/execution.h>
#include <qml/offguideleter.h>

#include <QObject>

#include <cstddef>
#include <functional>
#include <memory>

namespace execution { class WorkerQueue; }

/** Background services for UI objects that QML creates, such as the
 * block clock dial and monospace output. The application owns one instance and
 * QML binds it as ApplicationModels.uiServices.
 *
 * close() ends the users' background work at shutdown: each user closes itself
 * when closed() is emitted, or immediately if it receives a closed instance.
 * Native handles and large buffers deleted via offGuiDelete() are drained on
 * the cleanup WorkerQueue before whenClosed() fires.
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
        // Deletes native handles and large buffers off the GUI thread.
        // Defaults to `utility` when omitted.
        std::shared_ptr<execution::WorkerQueue> cleanup{};
    };

    explicit UiServices(Callbacks callbacks, QObject* parent = nullptr);

    const Callbacks& callbacks() const { return m_callbacks; }
    std::function<execution::SubmitResult(std::shared_ptr<execution::Task>)> statusPost() const;
    execution::OffGuiDelete offGuiDelete() const;
    bool isClosed() const { return m_closed; }
    /** End all users' background work. Emits closed() once. */
    void close();

    /** Count of dropped objects whose off-GUI deletion has not finished yet. */
    size_t pendingDeletions() const;
    /** Call done on receiver's thread once background work and off-GUI deletions finish. */
    void whenClosed(QObject* receiver, std::function<void()> done);

Q_SIGNALS:
    void closed();

private:
    Callbacks m_callbacks;
    std::shared_ptr<execution::OffGuiDeleter> m_deleter;
    bool m_closed{false};
};

#endif // BITCOIN_QML_UISERVICES_H
