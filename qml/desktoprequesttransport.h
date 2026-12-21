// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_DESKTOPREQUESTTRANSPORT_H
#define BITCOIN_QML_DESKTOPREQUESTTRANSPORT_H

#include <qml/desktoprequestargs.h>

#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QObject>
#include <QString>

#include <chrono>
#include <functional>
#include <memory>
#include <vector>

namespace desktoprequest {

enum class TransferStatus { Primary, Forwarded, Missing, Rejected, Unknown };

struct TransferResult {
    TransferStatus status{TransferStatus::Rejected};
    QString error;
    size_t count{0};
};

struct TransportLimits {
    std::chrono::milliseconds connect{1000};
    std::chrono::milliseconds acknowledge{2500};
    std::chrono::milliseconds client{3000};
};

/** Synchronous client probe/forward — call from a worker queue (never GUI).
 * Returns Missing when no existing instance is listening for (directory, network). */
TransferResult ProbeExisting(const QString& profile_directory, const QString& network,
                             const std::vector<Input>& inputs,
                             TransportLimits limits = {});

/** Event-driven single-instance local socket listener living on the GUI thread.
 * Acquires a profile lock and accepts forwarded desktop requests without spawning
 * any background thread. */
class Server final : public QObject
{
    Q_OBJECT

public:
    using AcceptCallback = std::function<bool(std::vector<Input>)>;

    explicit Server(QObject* parent = nullptr, TransportLimits limits = {});
    ~Server() override;

    enum class ListenStatus { Listening, AlreadyRunning, Error };
    struct ListenResult {
        ListenStatus status{ListenStatus::Error};
        QString error;
    };
    struct PreparedEndpoint {
        ListenStatus status{ListenStatus::Error};
        QString error;
        QString endpoint;
        std::unique_ptr<QLockFile> lock;
    };

    /** Prepare lock and reclaim any stale socket off-GUI (may probe socket for up to 200 ms). */
    static PreparedEndpoint PrepareEndpoint(const QString& profile_directory, const QString& network);

    ListenResult listen(PreparedEndpoint prepared, AcceptCallback on_requests);
    ListenResult listen(const QString& profile_directory, const QString& network,
                        AcceptCallback on_requests);
    void close();
    bool isListening() const { return m_server.isListening(); }

private:
    void handleConnection();
    void processClient(QLocalSocket* socket);

    TransportLimits m_limits;
    AcceptCallback m_on_requests;
    QLocalServer m_server;
    std::unique_ptr<QLockFile> m_lock;
    std::vector<QLocalSocket*> m_clients;
    bool m_closed{false};
};

} // namespace desktoprequest

#endif // BITCOIN_QML_DESKTOPREQUESTTRANSPORT_H
