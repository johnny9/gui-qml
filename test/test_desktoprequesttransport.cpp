// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/desktoprequesttransport.h>
#include <qml/executor.h>
#include <qml/startupeffects.h>
#include <test/qt_test_registry.h>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <chrono>
#include <vector>

#ifndef Q_OS_WIN
#include <unistd.h>
#endif

namespace {
using namespace desktoprequest;
using namespace std::chrono_literals;

Input Request(int id, Origin origin = Origin::Arguments)
{
    return {Kind::Text, QStringLiteral("bitcoin:request-%1").arg(id), origin};
}

TransferResult ProbeOffGui(execution::WorkerQueue& pool, const QString& profile,
                           const std::vector<Input>& inputs, TransportLimits limits = {})
{
    return startup::Run(&pool, [profile, inputs, limits] {
        return ProbeExisting(profile, QStringLiteral("regtest"), inputs, limits);
    });
}
} // namespace

class DesktopRequestTransportTests : public QObject {
    Q_OBJECT
#ifndef Q_OS_WIN
    // Endpoints live in the user's runtime directory. Give the tests a short
    // private one so Unix socket path limits are respected and user endpoints
    // are untouched.
    QTemporaryDir m_runtime{QStringLiteral("/tmp/qit-XXXXXX")};
    QByteArray m_previous_runtime;
    bool m_had_runtime{false};
#endif
private Q_SLOTS:
#ifndef Q_OS_WIN
    void initTestCase()
    {
        QVERIFY(m_runtime.isValid());
        QVERIFY(QFile::setPermissions(m_runtime.path(), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        m_had_runtime = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
        m_previous_runtime = qgetenv("XDG_RUNTIME_DIR");
        qputenv("XDG_RUNTIME_DIR", QFile::encodeName(m_runtime.path()));
    }
    void cleanupTestCase()
    {
        if (m_had_runtime) qputenv("XDG_RUNTIME_DIR", m_previous_runtime); else qunsetenv("XDG_RUNTIME_DIR");
    }
#endif

    void missingProfileIsNotCreatedAndProbeReturnsMissing()
    {
        execution::Executor executor{execution::Executor::Config{}};
        auto pool = executor.makeQueue(execution::WorkerKind::Pool);
        const auto stop = qScopeGuard([&] { executor.stopAndJoin(); });
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto profile = directory.filePath(QStringLiteral("not-created/profile"));

        const auto absent = ProbeOffGui(pool, profile, {Request(1)});
        QVERIFY(absent.status == TransferStatus::Missing);
        QVERIFY(!QFileInfo::exists(profile));

        Server server;
        const auto listened = server.listen(profile, QStringLiteral("regtest"), [](auto) { return true; });
        QVERIFY2(listened.status == Server::ListenStatus::Listening, qPrintable(listened.error));
        QVERIFY(server.isListening());
        QVERIFY(!QFileInfo::exists(profile));
        server.close();
        QVERIFY(!server.isListening());
    }

#ifndef Q_OS_WIN
    void unsafeSharedTemporaryDirectoryDoesNotBlockDelivery()
    {
        const QString shared = QStringLiteral("/tmp/qml-intent-%1").arg(getuid());
        if (QFileInfo::exists(shared)) QSKIP("A shared payment-delivery directory already exists for this user");
        QVERIFY(QDir{}.mkdir(shared));
        const auto remove_shared = qScopeGuard([&] { QDir{shared}.removeRecursively(); });
        QVERIFY(QFile::setPermissions(shared, QFileDevice::Permissions{0x7777}));
        QTemporaryDir runtime;
        QVERIFY(runtime.isValid());
        QVERIFY(QFile::setPermissions(runtime.path(), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const auto previous = qgetenv("XDG_RUNTIME_DIR");
        const bool had_previous = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
        qputenv("XDG_RUNTIME_DIR", QFile::encodeName(runtime.path()));
        const auto restore = qScopeGuard([&] {
            if (had_previous) qputenv("XDG_RUNTIME_DIR", previous); else qunsetenv("XDG_RUNTIME_DIR");
        });

        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        Server server;
        const auto listened = server.listen(directory.path(), QStringLiteral("regtest"), [](auto) { return true; });
        QVERIFY2(listened.status == Server::ListenStatus::Listening, qPrintable(listened.error));
        const QDir endpoints{QDir{QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation)}.filePath(QStringLiteral("qml-intent"))};
#ifdef Q_OS_MACOS
        QVERIFY(!endpoints.entryList(QDir::System | QDir::NoDotAndDotDot).isEmpty());
#else
        QCOMPARE(endpoints.path(), QDir{runtime.path()}.filePath(QStringLiteral("qml-intent")));
        QCOMPARE(endpoints.entryList(QDir::System | QDir::NoDotAndDotDot).size(), 1);
#endif
        QVERIFY(QDir{shared}.isEmpty());
        server.close();
    }
#endif

    void secondaryForwardsInputsAndRejectsEmptyOrOverCapacity()
    {
        execution::Executor executor{execution::Executor::Config{}};
        auto pool = executor.makeQueue(execution::WorkerKind::Pool);
        const auto stop = qScopeGuard([&] { executor.stopAndJoin(); });
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto profile = directory.filePath(QStringLiteral("missing/profile"));

        std::vector<Input> received;
        Server primary;
        const auto listened = primary.listen(profile, QStringLiteral("regtest"), [&](std::vector<Input> batch) {
            if (received.size() + batch.size() > MAX_PENDING) return false;
            for (auto& item : batch) received.push_back(std::move(item));
            return true;
        });
        QVERIFY2(listened.status == Server::ListenStatus::Listening, qPrintable(listened.error));

        // Second server on the same profile sees AlreadyRunning.
        Server rival;
        QVERIFY(rival.listen(profile, QStringLiteral("regtest"), [](auto) { return true; }).status == Server::ListenStatus::AlreadyRunning);

        // Empty secondary probe is rejected with an explicit message.
        const auto empty_probe = ProbeOffGui(pool, profile, {});
        QVERIFY(empty_probe.status == TransferStatus::Rejected);
        QVERIFY(!empty_probe.error.isEmpty());

        // Valid inputs are forwarded and acknowledged.
        const auto forwarded = ProbeOffGui(pool, profile, {Request(1, Origin::FileOpen), Request(2)});
        QVERIFY(forwarded.status == TransferStatus::Forwarded);
        QCOMPARE(forwarded.count, size_t{2});
        QCOMPARE(received.size(), size_t{2});
        QCOMPARE(received[0].value, QStringLiteral("bitcoin:request-1"));
        QCOMPARE(received[1].value, QStringLiteral("bitcoin:request-2"));
        QVERIFY(received[0].origin == Origin::Forwarded);

        // Over-capacity batch is rejected atomically without partial acceptance.
        std::vector<Input> overflow;
        for (int id = 3; id <= 17; ++id) overflow.push_back(Request(id));
        const auto rejected = ProbeOffGui(pool, profile, overflow);
        QVERIFY(rejected.status == TransferStatus::Rejected);
        QCOMPARE(received.size(), size_t{2});

        // Different profile or network is isolated and can listen independently.
        QTemporaryDir other;
        QVERIFY(other.isValid());
        Server other_server;
        QVERIFY(other_server.listen(other.path(), QStringLiteral("regtest"), [](auto) { return true; }).status == Server::ListenStatus::Listening);
        Server other_network;
        QVERIFY(other_network.listen(profile, QStringLiteral("testnet"), [](auto) { return true; }).status == Server::ListenStatus::Listening);

        primary.close();
        // After primary closes, a new primary can reclaim and listen cleanly.
        QVERIFY(rival.listen(profile, QStringLiteral("regtest"), [](auto) { return true; }).status == Server::ListenStatus::Listening);
    }

    void closeWhileListeningReclaimsCleanly()
    {
        execution::Executor executor{execution::Executor::Config{}};
        auto pool = executor.makeQueue(execution::WorkerKind::Pool);
        const auto stop = qScopeGuard([&] { executor.stopAndJoin(); });
        QTemporaryDir directory;
        QVERIFY(directory.isValid());

        Server server;
        QVERIFY(server.listen(directory.path(), QStringLiteral("regtest"), [](auto) { return true; }).status == Server::ListenStatus::Listening);
        server.close();
        const auto after_close = ProbeOffGui(pool, directory.path(), {Request(1)});
        QVERIFY(after_close.status == TransferStatus::Missing);
    }
};
BITCOINQML_REGISTER_QT_TEST(DesktopRequestTransportTests)
#include <test_desktoprequesttransport.moc>
