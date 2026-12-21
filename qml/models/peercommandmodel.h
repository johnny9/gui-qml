// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_PEERCOMMANDMODEL_H
#define BITCOIN_QML_MODELS_PEERCOMMANDMODEL_H

#include <qml/asynctask.h>
#include <qml/guithread.h>
#include <qml/models/peerrecord.h>

#include <QObject>
#include <QPointer>
#include <QString>

#include <cstdint>
#include <functional>
#include <memory>

namespace interfaces {
class Node;
}
namespace execution {
class WorkerQueue;
}
class PeerDetailsModel;

/** Single-flight peer disconnect and ban commands for the Peers and PeerDetails pages.
 *
 * Captures an exact PeerConnection snapshot on request so selection changes or
 * NodeId reuse can never retarget a pending confirmation or in-flight command.
 */
class PeerCommandModel final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool pending READ pending NOTIFY changed)
    Q_PROPERTY(bool canStart READ canStart NOTIFY changed)
    Q_PROPERTY(Prompt prompt READ prompt NOTIFY changed)
    Q_PROPERTY(QObject* promptOwner READ promptOwner NOTIFY changed)
    Q_PROPERTY(QString targetAddress READ targetAddress NOTIFY changed)
    Q_PROPERTY(QString banDurationText READ banDurationText NOTIFY changed)
    Q_PROPERTY(QString errorText READ errorText NOTIFY changed)
    Q_PROPERTY(bool errorShown READ errorShown NOTIFY changed)
    Q_PROPERTY(QObject* errorOwner READ errorOwner NOTIFY changed)
    Q_PROPERTY(Outcome lastOutcome READ lastOutcome NOTIFY changed)

public:
    enum class BanDuration { Hour = 3600, Day = 86400, Week = 604800, Year = 31536000 };
    Q_ENUM(BanDuration)
    enum class Prompt { None, Disconnect, Ban };
    Q_ENUM(Prompt)
    enum class Outcome { Succeeded, Rejected, PartiallyApplied, Cancelled };
    Q_ENUM(Outcome)

    PeerCommandModel(interfaces::Node& node, std::shared_ptr<execution::WorkerQueue> node_queue,
                     guithread::Post post, std::function<bool()> ready, QObject* parent = nullptr);
    ~PeerCommandModel() override;

    bool pending() const { return m_task && m_task->busy(); }
    bool canStart() const { return !m_closed && !pending() && m_ready && m_ready(); }
    Prompt prompt() const { return m_prompt; }
    QObject* promptOwner() const { return m_prompt_owner; }
    QString targetAddress() const { return m_target.display_address; }
    QString banDurationText() const;
    QString errorText() const { return m_error; }
    bool errorShown() const { return m_error_shown; }
    QObject* errorOwner() const { return m_error_owner; }
    Outcome lastOutcome() const { return m_last_outcome; }

    Q_INVOKABLE bool requestDisconnect(PeerDetailsModel* peer, QObject* owner = nullptr);
    Q_INVOKABLE bool requestBan(PeerDetailsModel* peer, int duration, QObject* owner = nullptr);
    bool requestDisconnect(const PeerConnection& target, QObject* owner = nullptr);
    bool requestBan(const PeerConnection& target, int64_t duration, QObject* owner = nullptr);

    Q_INVOKABLE bool confirm(QObject* owner = nullptr);
    Q_INVOKABLE bool cancel(QObject* owner = nullptr);
    Q_INVOKABLE void dismissError(QObject* owner = nullptr);

    void readinessChanged();
    void close();

Q_SIGNALS:
    void changed();
    void finished(PeerCommandModel::Outcome outcome, const QString& error);

private:
    struct ExecutionResult {
        Outcome outcome{Outcome::Rejected};
        QString error;
    };

    void complete(QPointer<QObject> owner, ExecutionResult result);

    interfaces::Node& m_node;
    std::function<bool()> m_ready;
    std::unique_ptr<execution::AsyncTask> m_task;
    Prompt m_prompt{Prompt::None};
    QPointer<QObject> m_prompt_owner;
    PeerConnection m_target;
    int64_t m_ban_duration{0};
    QString m_error;
    bool m_error_shown{false};
    QPointer<QObject> m_error_owner;
    Outcome m_last_outcome{Outcome::Cancelled};
    bool m_closed{false};
};

#endif // BITCOIN_QML_MODELS_PEERCOMMANDMODEL_H
