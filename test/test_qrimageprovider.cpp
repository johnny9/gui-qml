// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/uipreferences.h>
#include <qml/qrimageprovider.h>
#include <test/mocks/manualexecutor.h>
#include <test/qt_test_registry.h>

#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <deque>
#include <functional>
#include <memory>
#include <stdexcept>

namespace {
QImage Pixel(Qt::GlobalColor color) { QImage image{1, 1, QImage::Format_ARGB32}; image.fill(color); return image; }
} // namespace

class QRImageProviderTests : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void requestImageRendersAndReportsSize()
    {
        int renders{0};
        QString source;
        QRImageProvider provider{[&](const QString& id) {
            ++renders;
            source = id;
            QImage image{7, 7, QImage::Format_ARGB32};
            image.fill(Qt::red);
            return image;
        }};
        QSize size;
        const QImage result = provider.requestImage(QStringLiteral("original"), &size, {});
        QCOMPARE(renders, 1);
        QCOMPARE(source, QStringLiteral("original"));
        QCOMPARE(size, QSize(7, 7));
        QCOMPARE(result.size(), QSize(7, 7));
        QCOMPARE(result.pixelColor(0, 0), QColor{Qt::red});
    }

    void oversizedAndThrowingRequestsReturnNullImage()
    {
        int renders{0};
        QRImageProvider oversized_provider{[&](const QString&) { ++renders; return Pixel(Qt::red); }};
        QSize size;
        QVERIFY(oversized_provider.requestImage(QString(32 * 1024 + 1, 'a'), &size, {}).isNull());
        QCOMPARE(renders, 0);
        QVERIFY(!size.isValid());

        QRImageProvider throwing_provider{[](const QString&) -> QImage {
            throw std::runtime_error("encoder failure");
        }};
        QVERIFY(throwing_provider.requestImage(QStringLiteral("original"), &size, {}).isNull());
        QVERIFY(!size.isValid());
    }

    void realRendererPreservesModuleGridAndColors()
    {
        QRImageProvider provider;
        QSize size;
        const auto image = provider.requestImage(QStringLiteral("bitcoin%3Aoriginal?fg=%23ff0000&bg=%23ffffff"), &size, {});
        QVERIFY(!image.isNull());
        QCOMPARE(size, image.size());
        if (image.size() == QSize{1, 1}) { QCOMPARE(image.pixelColor(0, 0).alpha(), 0); return; } // QR-disabled configuration.
        QVERIFY(image.width() >= 21 && image.width() <= 177);
        QCOMPARE(image.width(), image.height());
        bool red{false}, white{false};
        for (int y{0}; y < image.height(); ++y) {
            for (int x{0}; x < image.width(); ++x) {
                const auto pixel = image.pixelColor(x, y);
                QVERIFY(pixel == QColor{Qt::red} || pixel == QColor{Qt::white});
                red |= pixel == QColor{Qt::red};
                white |= pixel == QColor{Qt::white};
            }
        }
        QVERIFY(red && white);
    }

    void qmlControlBoundsSourceEncodingBeforeProviderAdmission()
    {
        Q_INIT_RESOURCE(bitcoin_qml);
        static const int preferences_type = qmlRegisterType<AppPreferences>("org.bitcoincore.qt", 1, 0, "AppPreferences");
        Q_UNUSED(preferences_type);
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        std::deque<std::function<void()>> preferences_gui;
        ManualExecutor preferences_transport;
        UiPreferencesNamespace identity;
        identity.file = directory.filePath(QStringLiteral("preferences.ini"));
        UiPreferencesStore preferences{&preferences_transport.executor(), execution::WorkerKind::Pool,
            [&](auto turn) { preferences_gui.push_back(std::move(turn)); }, std::move(identity)};
        const auto settle_preferences = [&] {
            for (int turn = 0; turn < 1024; ++turn) {
                preferences_transport.drain();
                if (preferences_gui.empty()) return true;
                auto callback = std::move(preferences_gui.front());
                preferences_gui.pop_front();
                callback();
            }
            return false;
        };
        const auto close_preferences = qScopeGuard([&] {
            preferences.close();
            QVERIFY(settle_preferences());
            QVERIFY(preferences_transport.quiescent());
        });
        preferences.start();
        QVERIFY(settle_preferences());
        QVERIFY(preferences.ready());
        int renders{0};
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("uiPreferencesStore"), &preferences);
        engine.addImageProvider(QStringLiteral("qr"), new QRImageProvider{[&](const QString&) { ++renders; return Pixel(Qt::red); }});
        QQmlComponent component{&engine, QUrl{QStringLiteral("qrc:/qml/controls/QRImage.qml")}};
        std::unique_ptr<QObject> image{component.create()};
        QVERIFY2(image, qPrintable(component.errorString()));
        QVERIFY(image->setProperty("code", QString(1'000'000, 'a')));
        QCOMPARE(image->property("source").toUrl(), QUrl{});
        QCOMPARE(renders, 0);
        QVERIFY(image->setProperty("code", QString{}));
        QCOMPARE(image->property("source").toUrl(), QUrl{});
    }

    void actualQmlImageLoadsAndReplacesSynchronously()
    {
        QQmlEngine engine;
        QList<QQmlError> warnings;
        QObject::connect(&engine, &QQmlEngine::warnings, &engine, [&](const auto& errors) { warnings.append(errors); });
        engine.addImageProvider(QStringLiteral("qr"), new QRImageProvider{[](const QString& id) {
            const int width = id == QStringLiteral("old") ? 7 : 13;
            QImage image{width, width, QImage::Format_ARGB32};
            image.fill(Qt::blue);
            return image;
        }});
        QQmlComponent component{&engine};
        component.setData("import QtQuick 2.15; Image { width: 64; height: 64; cache: false; source: \"image://qr/old\" }", QUrl{});
        std::unique_ptr<QObject> image{component.create()};
        QVERIFY2(image, qPrintable(component.errorString()));
        QCOMPARE(image->property("status").toInt(), 1); // Ready.
        QCOMPARE(image->property("sourceSize").toSize(), QSize(7, 7));
        QVERIFY(image->setProperty("source", QUrl{QStringLiteral("image://qr/new")}));
        QCOMPARE(image->property("status").toInt(), 1); // Ready.
        QCOMPARE(image->property("sourceSize").toSize(), QSize(13, 13));
        QCOMPARE(image->property("source").toUrl(), QUrl{QStringLiteral("image://qr/new")});
        QVERIFY(warnings.isEmpty());
    }
};
BITCOINQML_REGISTER_QT_TEST(QRImageProviderTests)
#include <test_qrimageprovider.moc>
