// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/test/testbridge.h>
#include <QColor>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QAbstractListModel>
#include <QLocalSocket>
#include <QQuickItem>
#include <QQuickWindow>
#include <QPointer>
#include <QTemporaryDir>
#include <QUrl>
#include <QtTest/QtTest>
#include <memory>
#include <vector>
#include <limits>

class BridgeActionPort final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(quint64 operationId READ operationId CONSTANT)
    Q_PROPERTY(Phase phase READ phase CONSTANT)
public:
    enum class Phase { Waiting, Ready };
    Q_ENUM(Phase)
    quint64 operation_id{0};
    int requests{0}, boolean_calls{0}, void_calls{0};
    QString original_path;
    QUrl original_url;
    int url_calls{0}, unsupported_calls{0};
    quint64 operationId() const { return operation_id; }
    Phase phase() const { return Phase::Ready; }
    Q_INVOKABLE quint64 request(const QString& path) { ++requests; original_path = path; return operation_id; }
    Q_INVOKABLE quint64 requestOriginal() { ++requests; return operation_id; }
    Q_INVOKABLE bool choose(const QUrl& url) { ++url_calls; original_url = url; return url.isValid() && url.isLocalFile(); }
    Q_INVOKABLE void unsupported(int) { ++unsupported_calls; }
    Q_INVOKABLE bool accepted() { ++boolean_calls; return true; }
    Q_INVOKABLE void unchanged() { ++void_calls; }
};

class BridgeRows final : public QAbstractListModel
{
public:
    QVariantMap entry{{QStringLiteral("text"), QStringLiteral("original")}, {QStringLiteral("isChange"), true},
        {QStringLiteral("amount"), QVariant::fromValue<long>(500000)}};
    mutable int reads{0};
    int rowCount(const QModelIndex& parent = {}) const override { return parent.isValid() ? 0 : 1; }
    QVariant data(const QModelIndex& index, int role) const override {
        if (!index.isValid() || index.row() != 0 || role != Qt::UserRole) return {};
        ++reads; return entry;
    }
    QHash<int, QByteArray> roleNames() const override { return {{Qt::UserRole, "entry"}}; }
};

struct BridgeFixture {
    QTemporaryDir directory;
    QQmlApplicationEngine engine;
    BridgeActionPort port;
    BridgeRows rows;
    std::unique_ptr<TestBridge> bridge;
    QLocalSocket client;
    bool valid{false};
    BridgeFixture() {
        if (!directory.isValid()) return;
        engine.loadData("import QtQuick 2.15; Item {objectName: 'root'}");
        if (engine.rootObjects().size() != 1) return;
        auto* root = engine.rootObjects().front();
        port.setParent(root); rows.setParent(root);
        root->setProperty("port", QVariant::fromValue(static_cast<QObject*>(&port)));
        port.setProperty("rows", QVariant::fromValue(static_cast<QObject*>(&rows)));
        port.setProperty("revision", QVariant::fromValue(quint64{7}));
        bridge = std::make_unique<TestBridge>(&engine, directory.filePath("bridge.sock"));
        client.connectToServer(directory.filePath("bridge.sock"));
        valid = client.waitForConnected(1000);
    }
    QJsonObject request(const QJsonObject& command) {
        client.write(QJsonDocument(command).toJson(QJsonDocument::Compact) + '\n'); client.flush();
        if (!QTest::qWaitFor([&] { return client.canReadLine(); }, 1000)) {
            QTest::qFail("Original bridge request did not return", __FILE__, __LINE__); return {};
        }
        return QJsonDocument::fromJson(client.readLine()).object();
    }
};

class TestBridgeTests : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void originalActionTicketsRemainLossless_data() {
        QTest::addColumn<quint64>("operation_id");
        QTest::newRow("refused-zero") << quint64{0};
        QTest::newRow("full-uint64") << std::numeric_limits<quint64>::max();
    }
    void originalActionTicketsRemainLossless() {
        QFETCH(quint64, operation_id); BridgeFixture f; QVERIFY(f.valid); f.port.operation_id = operation_id;
        for (const auto& method : {QStringLiteral("request"), QStringLiteral("requestOriginal")}) {
            QJsonObject command{{"cmd", "invoke_property_object"}, {"objectName", "root"}, {"prop", "port"}, {"method", method}};
            if (method == QLatin1String("request")) command["args"] = QJsonArray{QStringLiteral("owned-path")};
            const auto result = f.request(command); QVERIFY(!result.contains("error"));
            QCOMPARE(result.value("valueType").toString(), QStringLiteral("quint64"));
            QCOMPARE(result.value("value").toString(), QString::number(operation_id));
        }
        QCOMPARE(f.port.requests, 2); QCOMPARE(f.port.original_path, QStringLiteral("owned-path"));
        const auto observed = f.request({{"cmd", "get_property"}, {"objectName", "root"}, {"prop", "port.operationId"}});
        QCOMPARE(observed.value("valueType").toString(), QStringLiteral("quint64"));
        QCOMPARE(observed.value("value").toString(), QString::number(operation_id));
        const auto boolean = f.request({{"cmd", "invoke_property_object"}, {"objectName", "root"}, {"prop", "port"}, {"method", "accepted"}});
        QVERIFY(boolean.value("value").isBool()); QVERIFY(boolean.value("value").toBool()); QCOMPARE(f.port.boolean_calls, 1);
        const auto nothing = f.request({{"cmd", "invoke_property_object"}, {"objectName", "root"}, {"prop", "port"}, {"method", "unchanged"}});
        QVERIFY(!nothing.contains("error")); QVERIFY(!nothing.contains("value")); QCOMPARE(f.port.void_calls, 1);
    }
    void propertyActionsPreserveTypedArguments_data() {
        QTest::addColumn<int>("kind");
        QTest::newRow("implicit-url") << 0; QTest::newRow("explicit-url") << 1;
        QTest::newRow("string-control") << 2; QTest::newRow("nonstring-rejected") << 3;
        QTest::newRow("unsupported-type-rejected") << 4; QTest::newRow("invalid-url-original-refusal") << 5;
    }
    void propertyActionsPreserveTypedArguments() {
        QFETCH(int, kind); BridgeFixture f; QVERIFY(f.valid); f.port.operation_id = 7;
        const auto original = QUrl::fromLocalFile(QStringLiteral("/original path/caf\u00e9.png"));
        QJsonObject command{{"cmd", "invoke_property_object"}, {"objectName", "root"}, {"prop", "port"},
            {"method", kind == 1 ? "choose(QUrl)" : kind == 2 ? "request" : kind == 4 ? "unsupported(int)" : "choose"},
            {"args", QJsonArray{kind == 5 ? QStringLiteral("http://[") : original.toString()}}};
        if (kind == 3) command["args"] = QJsonArray{23};
        const auto result = f.request(command);
        if (kind == 3 || kind == 4) {
            QVERIFY(result.contains("error")); QCOMPARE(f.port.url_calls, 0); QCOMPARE(f.port.requests, 0);
        } else if (kind == 2) {
            QVERIFY(!result.contains("error")); QCOMPARE(result.value("value").toString(), QStringLiteral("7"));
            QCOMPARE(f.port.original_path, original.toString()); QCOMPARE(f.port.requests, 1); QCOMPARE(f.port.url_calls, 0);
        } else {
            QVERIFY(!result.contains("error")); QVERIFY(result.value("value").isBool());
            QCOMPARE(result.value("value").toBool(), kind != 5); QCOMPARE(f.port.url_calls, 1);
            QCOMPARE(f.port.original_url, kind == 5 ? QUrl{QStringLiteral("http://[")} : original);
        }
        QCOMPARE(f.port.unsupported_calls, 0);
    }
    void scopedLookupKeepsTheOriginalCard_data() {
        QTest::addColumn<int>("kind");
        QTest::newRow("original-modal") << 0; QTest::newRow("missing-scope") << 1;
        QTest::newRow("ambiguous-scope") << 2; QTest::newRow("ambiguous-child") << 3;
        QTest::newRow("missing-child-no-global-fallback") << 4; QTest::newRow("empty-segment") << 5;
    }
    void scopedLookupKeepsTheOriginalCard() {
        QFETCH(int, kind); BridgeFixture f; QVERIFY(f.valid);
        auto* root = f.engine.rootObjects().front();
        QQuickItem background{qobject_cast<QQuickItem*>(root)}; background.setObjectName(QStringLiteral("background"));
        QQuickItem modal{qobject_cast<QQuickItem*>(root)}; modal.setObjectName(QStringLiteral("originalModal"));
        QQuickItem background_button{&background}; background_button.setObjectName(QStringLiteral("sameAction"));
        background_button.setProperty("receipt", QStringLiteral("background"));
        QQuickItem original_button{&modal}; original_button.setObjectName(QStringLiteral("sameAction"));
        original_button.setProperty("receipt", QStringLiteral("original"));
        QQuickItem duplicate_scope{qobject_cast<QQuickItem*>(root)}; duplicate_scope.setObjectName(QStringLiteral("otherModal"));
        QQuickItem duplicate_button{&modal}; duplicate_button.setObjectName(QStringLiteral("otherAction"));
        if (kind == 2) duplicate_scope.setObjectName(QStringLiteral("originalModal"));
        if (kind == 3) duplicate_button.setObjectName(QStringLiteral("sameAction"));
        if (kind == 4) original_button.setObjectName(QStringLiteral("differentAction"));
        const auto name = kind == 1 ? QStringLiteral("missingModal/sameAction") :
            kind == 5 ? QStringLiteral("originalModal//sameAction") : QStringLiteral("originalModal/sameAction");
        const auto result = f.request({{"cmd", "get_property"}, {"objectName", name}, {"prop", "receipt"}});
        if (kind == 0) { QVERIFY(!result.contains("error")); QCOMPARE(result.value("value").toString(), QStringLiteral("original")); }
        else QVERIFY(result.contains("error"));
        QCOMPARE(background_button.property("receipt").toString(), QStringLiteral("background"));
    }
    void namedEnumsUseActualMetaObject() {
        BridgeFixture f; QVERIFY(f.valid);
        const auto result = f.request({{"cmd", "get_enum_property"}, {"objectName", "root"}, {"prop", "port.phase"}});
        QVERIFY(!result.contains("error")); QCOMPARE(result.value("enum").toString(), QStringLiteral("Phase"));
        QCOMPARE(result.value("key").toString(), QStringLiteral("Ready"));
        const auto rejected = f.request({{"cmd", "get_enum_property"}, {"objectName", "root"}, {"prop", "port.operationId"}});
        QVERIFY(rejected.contains("error")); QCOMPARE(f.port.requests, 0);
    }
    void modelRowsStayBoundedAndOriginal_data() {
        QTest::addColumn<int>("case_kind");
        QTest::newRow("original") << 0; QTest::newRow("stale-revision") << 1;
        QTest::newRow("wrong-inventory") << 2; QTest::newRow("oversized-role") << 3;
        QTest::newRow("same-revision-replacement-model") << 4;
        QTest::newRow("oversized-string-list") << 5;
    }
    void modelRowsStayBoundedAndOriginal() {
        QFETCH(int, case_kind); BridgeRows replacement; BridgeFixture f; QVERIFY(f.valid);
        if (case_kind == 3) f.rows.entry[QStringLiteral("text")] = QString(1025, 'x');
        if (case_kind == 5) {
            QStringList values; values.reserve(33);
            for (int row{0}; row < 33; ++row) values.append(QStringLiteral("x"));
            f.rows.entry[QStringLiteral("text")] = values;
        }
        const auto original = f.request({{"cmd", "get_model_row"}, {"objectName", "root"}, {"prop", "port.rows"},
            {"row", -1}, {"revisionProperty", "port.revision"}, {"revision", "7"}});
        QVERIFY(!original.contains("error")); QCOMPARE(f.rows.reads, 0);
        if (case_kind == 4) f.port.setProperty("rows", QVariant::fromValue(static_cast<QObject*>(&replacement)));
        QJsonObject command{{"cmd", "get_model_row"}, {"objectName", "root"}, {"prop", "port.rows"},
            {"row", 0}, {"role", "entry"}, {"expectedRows", case_kind == 2 ? 2 : 1},
            {"modelId", original.value("modelId")}, {"revisionProperty", "port.revision"}, {"revision", case_kind == 1 ? "6" : "7"}};
        const auto result = f.request(command);
        if (case_kind != 0) {
            QVERIFY(result.contains("error")); QCOMPARE(f.rows.reads, case_kind == 3 || case_kind == 5 ? 1 : 0);
        } else {
            QVERIFY(!result.contains("error")); QCOMPARE(result.value("rowCount").toInt(), 1);
            QCOMPARE(result.value("revision").toString(), QStringLiteral("7"));
            QCOMPARE(result.value("value").toObject().value("text").toString(), QStringLiteral("original"));
            QVERIFY(result.value("value").toObject().value("isChange").toBool()); QCOMPARE(f.rows.reads, 1);
            QCOMPARE(result.value("value").toObject().value("amount").toVariant().toLongLong(), qlonglong{500000});
            command["role"] = QStringLiteral("missing"); QVERIFY(f.request(command).contains("error"));
            QCOMPARE(f.rows.reads, 1);
            f.port.setProperty("revision", QVariant::fromValue(quint64{8}));
            command["role"] = QStringLiteral("entry"); QVERIFY(f.request(command).contains("error"));
            QCOMPARE(f.rows.reads, 1);
        }
        QCOMPARE(replacement.reads, 0);
        QCOMPARE(f.rows.entry.value(QStringLiteral("isChange")).toBool(), true);
    }
    void modelObservationInventoryReclaimsDestroyedOwners() {
        BridgeFixture f; QVERIFY(f.valid);
        std::vector<std::unique_ptr<BridgeRows>> models; models.reserve(129);
        QString first_id, last_id;
        const QJsonObject metadata{{"cmd", "get_model_row"}, {"objectName", "root"}, {"prop", "port.rows"}, {"row", -1}};
        for (int row{0}; row < 128; ++row) {
            models.push_back(std::make_unique<BridgeRows>());
            f.port.setProperty("rows", QVariant::fromValue(static_cast<QObject*>(models.back().get())));
            const auto result = f.request(metadata); QVERIFY(!result.contains("error"));
            last_id = result.value("modelId").toString();
            if (!row) first_id = last_id;
            QCOMPARE(models.back()->reads, 0);
        }
        models.push_back(std::make_unique<BridgeRows>());
        f.port.setProperty("rows", QVariant::fromValue(static_cast<QObject*>(models.back().get())));
        QVERIFY(f.request(metadata).contains("error")); QCOMPARE(models.back()->reads, 0);
        const QPointer<BridgeRows> original{models.front().get()}; models.front().reset();
        QVERIFY(!original); // Observation is weak; destruction refunds capacity.
        const auto retried = f.request(metadata); QVERIFY(!retried.contains("error"));
        const auto new_id = retried.value("modelId").toString();
        QVERIFY(new_id != first_id && new_id != last_id);
        auto stale = metadata; stale["modelId"] = first_id;
        QVERIFY(f.request(stale).contains("error")); QCOMPARE(models.back()->reads, 0);
    }
    void traversalPreservesDepthOrderAndSharedIdentity()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        QQmlApplicationEngine engine;
        engine.loadData("import QtQuick 2.15; Item {objectName: 'root'}");
        QCOMPARE(engine.rootObjects().size(), 1);
        auto* root = qobject_cast<QQuickItem*>(engine.rootObjects().front());
        QVERIFY(root);
        auto* shared = new QQuickItem(root);
        shared->setObjectName("shared"); // Both QObject and visual child.
        std::vector<std::unique_ptr<QObject>> chain;
        QObject* parent = shared;
        constexpr int depth{1200};
        for (int i = 0; i < depth; ++i) {
            auto child = std::make_unique<QObject>(parent);
            child->setObjectName(QString::number(i));
            parent = child.get();
            chain.push_back(std::move(child));
        }
        auto visual_only = std::make_unique<QQuickItem>();
        visual_only->setParentItem(root);
        visual_only->setObjectName("visual-only");
        TestBridge bridge{&engine, directory.filePath("bridge.sock")};
        QLocalSocket client;
        client.connectToServer(directory.filePath("bridge.sock"));
        QVERIFY(client.waitForConnected(1000));
        client.write("{\"cmd\":\"list_objects\"}\n");
        client.flush();
        QTRY_VERIFY(client.canReadLine());
        const auto objects = QJsonDocument::fromJson(client.readLine()).object().value("objects").toArray();
        QCOMPARE(objects.size(), depth + 3);
        QCOMPARE(objects[0].toObject().value("objectName").toString(), QString{"root"});
        QCOMPARE(objects[1].toObject().value("objectName").toString(), QString{"shared"});
        for (int i = 0; i < depth; ++i) {
            const auto entry = objects[i + 2].toObject();
            QCOMPARE(entry.value("objectName").toString(), QString::number(i));
            QCOMPARE(entry.value("depth").toInt(), i + 2);
        }
        QCOMPARE(objects.last().toObject().value("objectName").toString(), QString{"visual-only"});
        QCOMPARE(objects.last().toObject().value("depth").toInt(), 1);
        client.disconnectFromServer();
        // Destroy the fixture iteratively too, independently of traversal.
        while (!chain.empty()) chain.pop_back();
    }
    void layoutIssuesDetectsClippingOverflowAndSameLayerOverlap()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        {
            QFile tooltip_qml{directory.filePath(QStringLiteral("Tooltip.qml"))};
            QVERIFY(tooltip_qml.open(QIODevice::WriteOnly | QIODevice::Truncate));
            tooltip_qml.write(R"QML(
                import QtQuick 2.15
                Item {
                    property alias text: label.text
                    implicitWidth: 140
                    implicitHeight: 32
                    Text {
                        id: label
                        objectName: "tooltipLabel"
                        anchors.centerIn: parent
                        font.pixelSize: 14
                    }
                }
            )QML");
        }
        {
            QFile main_qml{directory.filePath(QStringLiteral("Main.qml"))};
            QVERIFY(main_qml.open(QIODevice::WriteOnly | QIODevice::Truncate));
            main_qml.write(R"QML(
                import QtQuick 2.15
                import QtQuick.Controls 2.15
                import QtQuick.Layouts 1.15
                ApplicationWindow {
                    id: win
                    width: 480
                    height: 400
                    visible: true

                    Text {
                        objectName: "cleanLabel"
                        x: 16; y: 16; width: 200; height: 24
                        text: "Clean"
                        font.pixelSize: 14
                    }
                    Text {
                        objectName: "clippedLabel"
                        x: 16; y: 50; width: 30; height: 24
                        text: "Unelided horizontal overflow text"
                        font.pixelSize: 14
                    }
                    Text {
                        objectName: "verticalClippedLabel"
                        x: 16; y: 84; width: 200; height: 10
                        text: "Tall"
                        font.pixelSize: 24
                    }
                    Text {
                        objectName: "elidedLabel"
                        x: 16; y: 120; width: 30; height: 24
                        elide: Text.ElideRight
                        text: "Elided text belongs to truncated_texts"
                        font.pixelSize: 14
                    }
                    ItemDelegate {
                        objectName: "paddedDelegate"
                        x: 240; y: 84; width: 220; height: 36
                        topPadding: 12; bottomPadding: 12
                        contentItem: Text {
                            objectName: "paddedLabel"
                            text: "Padded"
                            verticalAlignment: Text.AlignVCenter
                            font.pixelSize: 16
                        }
                    }
                    ItemDelegate {
                        objectName: "overflowDelegate"
                        x: 16; y: 154; width: 200; height: 20
                        padding: 0
                        contentItem: Item {
                            Text {
                                objectName: "overflowText"
                                x: 0; y: 16; width: 180; height: 20
                                text: "Overflow"
                                font.pixelSize: 14
                            }
                        }
                    }
                    Text {
                        objectName: "overlapA"
                        x: 240; y: 154; width: 200; height: 24
                        text: "Row A"
                        font.pixelSize: 14
                    }
                    Text {
                        objectName: "overlapB"
                        x: 240; y: 160; width: 200; height: 24
                        text: "Row B"
                        font.pixelSize: 14
                    }
                    Flickable {
                        x: 16; y: 240; width: 200; height: 40
                        contentWidth: 200; contentHeight: 600
                        clip: true
                        Text {
                            objectName: "offscreenLabel"
                            x: 0; y: 500; width: 20; height: 10
                            text: "Scrolled far outside viewport"
                            font.pixelSize: 20
                        }
                    }
                    Button {
                        objectName: "tooltipTrigger"
                        x: 240; y: 16; width: 36; height: 24
                        Tooltip {
                            objectName: "floatingTooltip"
                            x: -224; y: 0
                            text: "Hint"
                        }
                    }
                    Popup {
                        objectName: "layerPopup"
                        x: 10; y: 10; width: 220; height: 60
                        visible: true
                        contentItem: Text {
                            objectName: "popupLabel"
                            width: 200; height: 24
                            text: "Popup"
                            font.pixelSize: 14
                        }
                    }
                    Text {
                        objectName: "windowOverflowLabel"
                        x: 450; y: 200; width: 120; height: 24
                        text: "OutOfWindow"
                        font.pixelSize: 14
                    }
                    ScrollView {
                        objectName: "clippedScrollView"
                        x: 16; y: 300; width: 200; height: 40
                        clip: true
                        contentWidth: 200
                        contentHeight: 240
                        Item {
                            width: 200; height: 240
                            Text {
                                objectName: "scrollViewOffscreenLabel"
                                x: 0; y: 180; width: 200; height: 24
                                text: "Inside scroll view beyond window"
                                font.pixelSize: 14
                            }
                        }
                    }
                    Item {
                        objectName: "nestedColorHost"
                        x: 250; y: 210; width: 80; height: 30
                        property color accentColor: "transparent"
                        Item {
                            objectName: "nestedChildRect"
                            x: 10; y: 5; width: 40; height: 20
                        }
                    }
                    Control {
                        objectName: "dynamicGridRow"
                        x: 240; y: 310; width: 200; height: 32
                        contentItem: GridLayout {
                            anchors.fill: parent
                            Item { Layout.row: 0; Layout.column: 0; Layout.fillWidth: true }
                            Text {
                                objectName: "dynamicGridValue"
                                Layout.row: 0
                                Layout.column: 1
                                text: "-"
                                font.pixelSize: 14
                            }
                        }
                    }
                }
            )QML");
        }
        QQmlApplicationEngine engine;
        engine.load(QUrl::fromLocalFile(directory.filePath(QStringLiteral("Main.qml"))));
        QCOMPARE(engine.rootObjects().size(), 1);
        auto* window = qobject_cast<QQuickWindow*>(engine.rootObjects().front());
        QVERIFY(window != nullptr);
        QTRY_VERIFY(window->isVisible());
        QCoreApplication::processEvents();

        TestBridge bridge{&engine, directory.filePath("bridge.sock")};
        QLocalSocket client;
        client.connectToServer(directory.filePath("bridge.sock"));
        QVERIFY(client.waitForConnected(1000));

        const auto call = [&](const QByteArray& cmd) -> QJsonObject {
            client.write(cmd + '\n');
            client.flush();
            if (!QTest::qWaitFor([&] { return client.canReadLine(); }, 2000)) {
                QTest::qFail("Bridge layout_issues request did not return", __FILE__, __LINE__);
                return {};
            }
            return QJsonDocument::fromJson(client.readLine()).object();
        };

        const auto resp = call(R"({"cmd":"layout_issues"})");
        QVERIFY(resp.value("ok").toBool());
        const auto issues = resp.value("issues").toArray();

        bool saw_horizontal_clip{false};
        bool saw_vertical_clip{false};
        bool saw_container_overflow{false};
        bool saw_window_overflow{false};
        bool saw_overlap{false};
        for (const auto entry : issues) {
            const auto obj = entry.toObject();
            const QString kind = obj.value("kind").toString();
            const QString loc = obj.value("location").toString();
            const QString other = obj.value("otherLocation").toString();
            // Guards: clean, elided, control-padded, off-screen, popup, and tooltip text must not fire.
            QVERIFY2(loc != QLatin1String("cleanLabel") && other != QLatin1String("cleanLabel"),
                     qPrintable(QJsonDocument(obj).toJson(QJsonDocument::Compact)));
            QVERIFY2(loc != QLatin1String("elidedLabel"),
                     qPrintable(QJsonDocument(obj).toJson(QJsonDocument::Compact)));
            QVERIFY2(loc != QLatin1String("paddedLabel"),
                     qPrintable(QJsonDocument(obj).toJson(QJsonDocument::Compact)));
            QVERIFY2(loc != QLatin1String("offscreenLabel"),
                     qPrintable(QJsonDocument(obj).toJson(QJsonDocument::Compact)));
            QVERIFY2(loc != QLatin1String("scrollViewOffscreenLabel"),
                     qPrintable(QJsonDocument(obj).toJson(QJsonDocument::Compact)));
            QVERIFY2(loc != QLatin1String("popupLabel") && other != QLatin1String("popupLabel"),
                     qPrintable(QJsonDocument(obj).toJson(QJsonDocument::Compact)));
            QVERIFY2(loc != QLatin1String("tooltipLabel") && other != QLatin1String("tooltipLabel"),
                     qPrintable(QJsonDocument(obj).toJson(QJsonDocument::Compact)));

            if (kind == QLatin1String("text_clipped") && loc == QLatin1String("clippedLabel")) {
                QVERIFY(obj.value("overflowX").toDouble() > 2.0);
                saw_horizontal_clip = true;
            } else if (kind == QLatin1String("text_clipped") && loc == QLatin1String("verticalClippedLabel")) {
                QVERIFY(obj.value("overflowY").toDouble() > 2.0);
                saw_vertical_clip = true;
            } else if (kind == QLatin1String("container_overflow") && loc == QLatin1String("overflowText")) {
                QCOMPARE(obj.value("container").toString(), QStringLiteral("overflowDelegate"));
                QVERIFY(obj.value("overflow").toDouble() > 2.5);
                saw_container_overflow = true;
            } else if (kind == QLatin1String("window_overflow") && loc == QLatin1String("windowOverflowLabel")) {
                QVERIFY(obj.value("overflow").toDouble() > 2.5);
                saw_window_overflow = true;
            } else if (kind == QLatin1String("text_overlap") &&
                       ((loc == QLatin1String("overlapA") && other == QLatin1String("overlapB")) ||
                        (loc == QLatin1String("overlapB") && other == QLatin1String("overlapA")))) {
                saw_overlap = true;
            }
        }
        const QByteArray dump = QJsonDocument(issues).toJson(QJsonDocument::Compact);
        QVERIFY2(saw_horizontal_clip, dump.constData());
        QVERIFY2(saw_vertical_clip, dump.constData());
        QVERIFY2(saw_container_overflow, dump.constData());
        QVERIFY2(saw_window_overflow, dump.constData());
        QVERIFY2(saw_overlap, dump.constData());

        auto* color_host = window->findChild<QObject*>(QStringLiteral("nestedColorHost"));
        QVERIFY(color_host != nullptr);
        QVERIFY(color_host->setProperty("accentColor", QColor{0x12, 0x34, 0x56, 0x80}));
        const auto color_resp = call(R"({"cmd":"get_property","objectName":"nestedColorHost","prop":"accentColor"})");
        QCOMPARE(color_resp.value("value").toString(), QStringLiteral("#80123456"));

        const auto rect_resp = call(R"({"cmd":"get_scene_rect","objectName":"nestedColorHost/nestedChildRect"})");
        QVERIFY(rect_resp.value("ok").toBool());
        QCOMPARE(rect_resp.value("x").toDouble(), 260.0);
        QCOMPARE(rect_resp.value("y").toDouble(), 215.0);
        QCOMPARE(rect_resp.value("width").toDouble(), 40.0);
        QCOMPARE(rect_resp.value("height").toDouble(), 20.0);
        QCOMPARE(rect_resp.value("right").toDouble(), 300.0);
        QCOMPARE(rect_resp.value("bottom").toDouble(), 235.0);
        QCOMPARE(rect_resp.value("centerX").toDouble(), 280.0);
        QCOMPARE(rect_resp.value("centerY").toDouble(), 225.0);
        QCOMPARE(rect_resp.value("visible").toBool(), true);
        QCOMPARE(rect_resp.value("windowWidth").toInt(), 480);
        QCOMPARE(rect_resp.value("windowHeight").toInt(), 400);

        const auto missing_rect = call(R"({"cmd":"get_scene_rect","objectName":"doesNotExist"})");
        QVERIFY(missing_rect.contains("error"));

        auto* dynamic_value = window->findChild<QObject*>(QStringLiteral("dynamicGridValue"));
        QVERIFY(dynamic_value != nullptr);
        QVERIFY(dynamic_value->setProperty("text", QStringLiteral("1 sat/vB")));
        const auto after_growth = call(R"({"cmd":"layout_issues"})");
        QVERIFY(after_growth.value("ok").toBool());
        for (const auto entry : after_growth.value("issues").toArray()) {
            const auto obj = entry.toObject();
            const QString loc = obj.value("location").toString();
            const QString kind = obj.value("kind").toString();
            QVERIFY2(loc != QLatin1String("dynamicGridValue") ||
                         (kind != QLatin1String("container_overflow") && kind != QLatin1String("text_clipped")),
                     qPrintable(QJsonDocument(obj).toJson(QJsonDocument::Compact)));
        }

        client.disconnectFromServer();
        window->close();
    }
};

#include <test/qt_test_registry.h>
BITCOINQML_REGISTER_QT_TEST(TestBridgeTests)
#include <test_testbridge.moc>
