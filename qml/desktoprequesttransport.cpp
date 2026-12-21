// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/desktoprequesttransport.h>
#include <util/fs.h>

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QStandardPaths>
#include <QTimer>

#include <algorithm>
#include <cerrno>
#include <system_error>
#include <utility>

#ifdef Q_OS_WIN
#include <windows.h>
#include <aclapi.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace desktoprequest {
namespace {

constexpr qsizetype MAX_FRAME{128 * 1024};
constexpr size_t MAX_CLIENTS{4};

QString NormalizeProfile(const QString& directory)
{
    const auto input = fs::PathFromString(directory.toStdString());
    if (!input.is_absolute()) return {};
    std::error_code error;
    const fs::path normalized = fs::weakly_canonical(input, error);
    if (error) return {};
    if (fs::exists(normalized) && !fs::is_directory(normalized)) return {};
    return QString::fromStdString(fs::PathToString(normalized));
}

bool SameUser(QLocalSocket& socket)
{
#ifdef Q_OS_WIN
    PSID owner{nullptr};
    PSECURITY_DESCRIPTOR descriptor{nullptr};
    if (GetSecurityInfo(reinterpret_cast<HANDLE>(socket.socketDescriptor()), SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION,
                        &owner, nullptr, nullptr, nullptr, &descriptor) != ERROR_SUCCESS) {
        return false;
    }
    HANDLE process_token{nullptr};
    bool same{false};
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &process_token)) {
        DWORD size{0};
        GetTokenInformation(process_token, TokenUser, nullptr, 0, &size);
        if (size && size <= 64 * 1024) {
            std::vector<unsigned char> bytes(size);
            if (GetTokenInformation(process_token, TokenUser, bytes.data(), size, &size)) {
                same = owner && IsValidSid(owner)
                    && EqualSid(owner, reinterpret_cast<TOKEN_USER*>(bytes.data())->User.Sid);
            }
        }
        CloseHandle(process_token);
    }
    LocalFree(descriptor);
    return same;
#else
    (void)socket;
    return true;
#endif
}

struct EndpointPaths {
    bool ok{false};
    bool missing_dir{false};
    QString endpoint;
    QString lock_path;
    QString error;
};

EndpointPaths ResolveEndpoint(const QString& directory, const QString& network, bool create_dir)
{
    const auto canonical = NormalizeProfile(directory);
    if (canonical.isEmpty()) {
        return {false, false, {}, {}, QStringLiteral("Could not resolve the payment-request data directory.")};
    }
    QString private_directory;
#ifndef Q_OS_WIN
    const auto runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (runtime.isEmpty()) {
        return {false, false, {}, {}, QStringLiteral("The private payment-delivery directory is unavailable or unsafe.")};
    }
    private_directory = QDir{runtime}.filePath(QStringLiteral("qml-intent"));
    const auto encoded = QFile::encodeName(private_directory);
    if (create_dir) (void)mkdir(encoded.constData(), 0700);
    struct stat info{};
    if (lstat(encoded.constData(), &info)) {
        if (!create_dir && errno == ENOENT) return {false, true, {}, {}, {}};
        return {false, false, {}, {}, QStringLiteral("The private payment-delivery directory is unavailable or unsafe.")};
    }
    if (!S_ISDIR(info.st_mode) || info.st_uid != getuid() || (info.st_mode & 0077)) {
        return {false, false, {}, {}, QStringLiteral("The private payment-delivery directory is unavailable or unsafe.")};
    }
    private_directory = QFileInfo{private_directory}.canonicalFilePath();
#else
    (void)create_dir;
    private_directory = QDir::tempPath();
#endif
    const QString identity = canonical + QLatin1Char('\n') + network;
    const auto digest = QCryptographicHash::hash(identity.toUtf8(), QCryptographicHash::Sha256).toHex().first(24);
#ifndef Q_OS_WIN
    const auto endpoint = QDir{private_directory}.filePath(QString::fromLatin1(digest));
    if (QFile::encodeName(endpoint).size() > 100) {
        return {false, false, {}, {}, QStringLiteral("The payment-delivery path is too long.")};
    }
#else
    const QString endpoint = QStringLiteral("qml-intent-") + QString::fromLatin1(digest);
#endif
    const QString lock_path = QDir{private_directory}.filePath(QString::fromLatin1(digest) + QStringLiteral(".lock"));
    return {true, false, endpoint, lock_path, {}};
}

QByteArray EncodeFrame(QJsonObject object)
{
    object.insert(QStringLiteral("version"), 1);
    return QJsonDocument{object}.toJson(QJsonDocument::Compact) + '\n';
}

bool ValidVersion(const QJsonObject& object)
{
    return object.value(QStringLiteral("version")).isDouble()
        && object.value(QStringLiteral("version")).toDouble() == 1;
}

} // namespace

TransferResult ProbeExisting(const QString& profile_directory, const QString& network,
                             const std::vector<Input>& inputs, TransportLimits limits)
{
    const auto paths = ResolveEndpoint(profile_directory, network, /*create_dir=*/false);
    if (!paths.ok) {
        if (paths.missing_dir) return {TransferStatus::Missing, {}, 0};
        return {TransferStatus::Rejected, paths.error, 0};
    }
#ifndef Q_OS_WIN
    const auto encoded = QFile::encodeName(paths.endpoint);
    struct stat peer{};
    if (lstat(encoded.constData(), &peer)) {
        if (errno == ENOENT) return {TransferStatus::Missing, {}, 0};
        return {TransferStatus::Rejected, QStringLiteral("The payment-delivery endpoint could not be inspected."), 0};
    }
    if (!S_ISSOCK(peer.st_mode) || peer.st_uid != getuid()) {
        return {TransferStatus::Rejected, QStringLiteral("The running GUI's payment-delivery endpoint is unsafe."), 0};
    }
#endif
    QLocalSocket socket;
    socket.setReadBufferSize(MAX_FRAME + 1);
    socket.connectToServer(paths.endpoint);
    if (!socket.waitForConnected(static_cast<int>(limits.connect.count()))) {
        if (socket.error() == QLocalSocket::ServerNotFoundError
            || socket.error() == QLocalSocket::ConnectionRefusedError) {
            return {TransferStatus::Missing, {}, 0};
        }
        return {TransferStatus::Rejected, QStringLiteral("The existing payment-delivery endpoint could not be contacted."), 0};
    }
    if (!SameUser(socket)) {
        return {TransferStatus::Rejected, QStringLiteral("The running GUI's payment-delivery endpoint is unsafe."), 0};
    }
    if (inputs.empty()) {
        return {TransferStatus::Rejected, QStringLiteral("Another GUI is already using this data directory."), 0};
    }

    QJsonArray items;
    for (const auto& input : inputs) {
        if (QString::fromUtf8(input.value.toUtf8()) != input.value) {
            return {TransferStatus::Rejected, QStringLiteral("The payment requests could not be encoded without changing their values."), 0};
        }
        items.append(QJsonObject{
            {QStringLiteral("kind"), input.kind == Kind::File ? QStringLiteral("file") : QStringLiteral("text")},
            {QStringLiteral("value"), input.value},
        });
    }
    const QByteArray frame = EncodeFrame({{QStringLiteral("items"), items}});
    if (frame.size() > MAX_FRAME) {
        return {TransferStatus::Rejected, QStringLiteral("The payment requests are too large for delivery."), 0};
    }
    if (socket.write(frame) != frame.size()
        || !socket.waitForBytesWritten(static_cast<int>(limits.acknowledge.count()))) {
        return {TransferStatus::Unknown, QStringLiteral("Delivery to the running GUI could not be confirmed. Check that GUI before trying again."), 0};
    }
    while (!socket.canReadLine() && socket.bytesAvailable() <= MAX_FRAME) {
        if (!socket.waitForReadyRead(static_cast<int>(limits.acknowledge.count()))) break;
    }
    if (!socket.canReadLine() || socket.bytesAvailable() > MAX_FRAME) {
        return {TransferStatus::Unknown, QStringLiteral("Delivery to the running GUI could not be confirmed. Check that GUI before trying again."), 0};
    }
    QJsonParseError parse_error;
    const auto document = QJsonDocument::fromJson(socket.readLine(MAX_FRAME + 1), &parse_error);
    if (parse_error.error != QJsonParseError::NoError || !document.isObject() || !ValidVersion(document.object())) {
        return {TransferStatus::Unknown, QStringLiteral("Delivery to the running GUI could not be confirmed. Check that GUI before trying again."), 0};
    }
    const QString status = document.object().value(QStringLiteral("status")).toString();
    if (status == QLatin1String("accepted")) {
        return {TransferStatus::Forwarded, {}, inputs.size()};
    }
    return {TransferStatus::Rejected, QStringLiteral("The running GUI could not accept these requests."), 0};
}

Server::Server(QObject* parent, TransportLimits limits)
    : QObject(parent), m_limits(limits)
{
    m_server.setSocketOptions(QLocalServer::UserAccessOption);
    connect(&m_server, &QLocalServer::newConnection, this, &Server::handleConnection);
}

Server::~Server() { close(); }

Server::PreparedEndpoint Server::PrepareEndpoint(const QString& profile_directory, const QString& network)
{
    const auto paths = ResolveEndpoint(profile_directory, network, /*create_dir=*/true);
    if (!paths.ok) return {ListenStatus::Error, paths.error, {}, {}};

    auto lock = std::make_unique<QLockFile>(paths.lock_path);
    lock->setStaleLockTime(0);
    if (!lock->tryLock(0)) {
        return {ListenStatus::AlreadyRunning, {}, {}, {}};
    }

    // Reclaim a stale socket left behind by a crashed process.
    QLocalSocket probe;
    probe.connectToServer(paths.endpoint);
    if (probe.waitForConnected(200)) {
        return {ListenStatus::AlreadyRunning, {}, {}, {}};
    }
    if (probe.error() != QLocalSocket::ServerNotFoundError
        && probe.error() != QLocalSocket::ConnectionRefusedError) {
        return {ListenStatus::Error, QStringLiteral("The payment-delivery endpoint could not be inspected."), {}, {}};
    }
#ifndef Q_OS_WIN
    const auto encoded = QFile::encodeName(paths.endpoint);
    struct stat socket_info{};
    if (lstat(encoded.constData(), &socket_info) == 0) {
        if (!S_ISSOCK(socket_info.st_mode) || socket_info.st_uid != getuid()
            || !QLocalServer::removeServer(paths.endpoint)) {
            return {ListenStatus::Error, QStringLiteral("The payment-delivery endpoint could not be reclaimed."), {}, {}};
        }
    }
#endif
    return {ListenStatus::Listening, {}, paths.endpoint, std::move(lock)};
}

Server::ListenResult Server::listen(PreparedEndpoint prepared, AcceptCallback on_requests)
{
    close();
    m_closed = false;
    m_on_requests = std::move(on_requests);

    if (prepared.status != ListenStatus::Listening) {
        return {prepared.status, std::move(prepared.error)};
    }
    if (!m_server.listen(prepared.endpoint)) {
        return {ListenStatus::Error, QStringLiteral("The payment-delivery listener could not start.")};
    }
    m_lock = std::move(prepared.lock);
    return {ListenStatus::Listening, {}};
}

Server::ListenResult Server::listen(const QString& profile_directory, const QString& network,
                                    AcceptCallback on_requests)
{
    return listen(PrepareEndpoint(profile_directory, network), std::move(on_requests));
}

void Server::close()
{
    m_closed = true;
    m_on_requests = {};
    m_server.close();
    const auto clients = std::exchange(m_clients, {});
    for (QLocalSocket* client : clients) {
        if (!client) continue;
        client->disconnect(this);
        client->abort();
        client->deleteLater();
    }
    m_lock.reset();
}

void Server::handleConnection()
{
    while (QLocalSocket* socket = m_server.nextPendingConnection()) {
        if (m_closed || m_clients.size() >= MAX_CLIENTS || !SameUser(*socket)) {
            socket->abort();
            socket->deleteLater();
            continue;
        }
        socket->setReadBufferSize(MAX_FRAME + 1);
        m_clients.push_back(socket);
        const QPointer<QLocalSocket> guarded{socket};
        auto* timeout = new QTimer(socket);
        timeout->setSingleShot(true);
        connect(timeout, &QTimer::timeout, socket, [guarded] {
            if (guarded) guarded->abort();
        });
        timeout->start(static_cast<int>(m_limits.client.count()));
        connect(socket, &QLocalSocket::readyRead, this, [this, guarded] {
            if (guarded) processClient(guarded);
        });
        connect(socket, &QLocalSocket::disconnected, this, [this, socket] {
            m_clients.erase(std::remove(m_clients.begin(), m_clients.end(), socket), m_clients.end());
            socket->deleteLater();
        });
        if (socket->canReadLine() || socket->bytesAvailable() > MAX_FRAME) {
            processClient(socket);
        }
    }
}

void Server::processClient(QLocalSocket* socket)
{
    if (!socket) return;
    if (socket->bytesAvailable() > MAX_FRAME) {
        socket->abort();
        return;
    }
    if (!socket->canReadLine()) return;

    const QByteArray line = socket->readLine(MAX_FRAME + 1);
    QJsonParseError parse_error;
    const auto document = QJsonDocument::fromJson(line, &parse_error);
    bool accepted{false};
    if (parse_error.error == QJsonParseError::NoError && document.isObject() && ValidVersion(document.object())) {
        const QJsonArray items = document.object().value(QStringLiteral("items")).toArray();
        if (!items.isEmpty() && static_cast<size_t>(items.size()) <= MAX_PENDING) {
            std::vector<Input> parsed;
            parsed.reserve(static_cast<size_t>(items.size()));
            bool valid{true};
            for (const auto entry : items) {
                if (!entry.isObject()) { valid = false; break; }
                const auto obj = entry.toObject();
                const QString kind_str = obj.value(QStringLiteral("kind")).toString();
                const QString value = obj.value(QStringLiteral("value")).toString();
                if ((kind_str != QLatin1String("text") && kind_str != QLatin1String("file"))
                    || value.isEmpty() || value.size() > MAX_INPUT_CHARS) {
                    valid = false;
                    break;
                }
                parsed.push_back(Input{
                    kind_str == QLatin1String("file") ? Kind::File : Kind::Text,
                    value,
                    Origin::Forwarded,
                });
            }
            if (valid && m_on_requests && !m_closed) {
                accepted = m_on_requests(std::move(parsed));
            }
        }
    }
    const QByteArray reply = EncodeFrame({{QStringLiteral("status"),
                                           accepted ? QStringLiteral("accepted") : QStringLiteral("rejected")}});
    socket->write(reply);
    socket->flush();
    socket->disconnectFromServer();
}

} // namespace desktoprequest
