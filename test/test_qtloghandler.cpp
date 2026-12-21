// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/qtloghandler.h>
#include <test/qt_test_registry.h>

#include <QtTest/QtTest>

#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

namespace {
struct Probe {
    std::mutex mutex;
    QStringList trace, debug, info, classification_inputs;
    QByteArray stderr_bytes;
    bool short_write{false}, flush_ok{true}, benign{false};
    int classifications{0};

    qtlog::Callbacks callbacks()
    {
        return {
            [this](const QByteArray& text) {
                std::lock_guard lock{mutex};
                trace << "write";
                stderr_bytes = text;
                return static_cast<size_t>(text.size()) - (short_write ? 1 : 0);
            },
            [this] {
                std::lock_guard lock{mutex};
                trace << "flush";
                return flush_ok;
            },
            [this](const QString& text) {
                std::lock_guard lock{mutex};
                trace << "debug";
                debug << text;
            },
            [this](const QString& text) {
                std::lock_guard lock{mutex};
                trace << "info";
                info << text;
            },
            [this](const QString& text) {
                std::lock_guard lock{mutex};
                ++classifications;
                classification_inputs << text;
                return benign;
            },
        };
    }
};
} // namespace

class QtLogHandlerTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void routingUsesStageSeverityAndBenignFilter_data()
    {
        QTest::addColumn<int>("type");
        QTest::addColumn<bool>("startup");
        QTest::addColumn<bool>("benign");
        QTest::addColumn<QString>("destination");
        QTest::addColumn<int>("classifications");
        QTest::newRow("main-debug") << int(QtDebugMsg) << false << false << QString{"debug"} << 0;
        QTest::newRow("main-benign-warning") << int(QtWarningMsg) << false << true << QString{"debug"} << 1;
        QTest::newRow("main-warning") << int(QtWarningMsg) << false << false << QString{"info"} << 1;
        QTest::newRow("main-info") << int(QtInfoMsg) << false << false << QString{"info"} << 0;
        QTest::newRow("main-critical") << int(QtCriticalMsg) << false << false << QString{"info"} << 0;
        QTest::newRow("main-fatal") << int(QtFatalMsg) << false << false << QString{"stderr"} << 0;
        QTest::newRow("startup-debug") << int(QtDebugMsg) << true << false << QString{"debug"} << 0;
        QTest::newRow("startup-info") << int(QtInfoMsg) << true << false << QString{"stderr"} << 0;
        QTest::newRow("startup-warning") << int(QtWarningMsg) << true << true << QString{"stderr"} << 0;
        QTest::newRow("startup-critical") << int(QtCriticalMsg) << true << false << QString{"stderr"} << 0;
        QTest::newRow("startup-fatal") << int(QtFatalMsg) << true << false << QString{"stderr"} << 0;
    }

    void routingUsesStageSeverityAndBenignFilter()
    {
        QFETCH(int, type);
        QFETCH(bool, startup);
        QFETCH(bool, benign);
        QFETCH(QString, destination);
        QFETCH(int, classifications);

        Probe probe;
        probe.benign = benign;
        const auto msg_type = static_cast<QtMsgType>(type);
        const auto stage = startup ? qtlog::Stage::Startup : qtlog::Stage::Main;
        const QString text = QString::fromUtf8("diagnostic-\xe2\x82\xac");
        QVERIFY(qtlog::Dispatch(msg_type, {}, text, stage, probe.callbacks()));
        QCOMPARE(probe.classifications, classifications);
        if (destination == "stderr") {
            QCOMPARE(probe.trace, QStringList({"write", "flush"}));
            QVERIFY(probe.debug.empty());
            QVERIFY(probe.info.empty());
            QCOMPARE(probe.stderr_bytes, qFormatLogMessage(msg_type, {}, text).toUtf8() + '\n');
        } else if (destination == "debug") {
            QCOMPARE(probe.trace, QStringList{"debug"});
            QCOMPARE(probe.debug, QStringList{text});
            QVERIFY(probe.info.empty());
        } else {
            QCOMPARE(probe.trace, QStringList{"info"});
            QCOMPARE(probe.info, QStringList{text});
            QVERIFY(probe.debug.empty());
        }
    }

    void stderrChecksBothWriteAndFlush_data()
    {
        QTest::addColumn<bool>("short_write");
        QTest::addColumn<bool>("flush_ok");
        QTest::newRow("complete") << false << true;
        QTest::newRow("short-write") << true << true;
        QTest::newRow("failed-flush") << false << false;
        QTest::newRow("both-fail") << true << false;
    }

    void stderrChecksBothWriteAndFlush()
    {
        QFETCH(bool, short_write);
        QFETCH(bool, flush_ok);
        Probe probe;
        probe.short_write = short_write;
        probe.flush_ok = flush_ok;
        const bool ok = qtlog::Dispatch(QtWarningMsg, {}, QStringLiteral("startup warning"),
                                        qtlog::Stage::Startup, probe.callbacks());
        QCOMPARE(ok, !short_write && flush_ok);
        QCOMPARE(probe.trace, QStringList({"write", "flush"}));
    }

    void concurrentDispatchIsThreadSafe()
    {
        Probe probe;
        const auto callbacks = probe.callbacks();
        std::vector<std::thread> threads;
        threads.reserve(4);
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&, t] {
                for (int i = 0; i < 32; ++i) {
                    qtlog::Dispatch(QtInfoMsg, {}, QStringLiteral("t%1-%2").arg(t).arg(i),
                                    (i % 2 == 0) ? qtlog::Stage::Main : qtlog::Stage::Startup,
                                    callbacks);
                }
            });
        }
        for (auto& thread : threads) thread.join();
        QCOMPARE(probe.info.size(), 64);
    }
};

#ifdef BITCOINQML_NO_TEST_MAIN
BITCOINQML_REGISTER_QT_TEST(QtLogHandlerTests)
#else
QTEST_MAIN(QtLogHandlerTests)
#endif
#include <test_qtloghandler.moc>
