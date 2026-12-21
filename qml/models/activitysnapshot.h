// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_ACTIVITYSNAPSHOT_H
#define BITCOIN_QML_MODELS_ACTIVITYSNAPSHOT_H

#include <qml/execution.h>
#include <qml/models/activityexportdata.h>
#include <QObject>

#include <QMap>
#include <QString>
#include <QVariant>
#include <QVariantMap>

#include <algorithm>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace walletopening { class Session; }

namespace activityview {
using Row = QMap<int, QVariant>;
using SharedRow = std::shared_ptr<const Row>;
struct Entry {
    QString id;
    SharedRow row;
};
struct Measure {
    int transactions{0}, requests{0};
    qint64 pending{0}, maximum{0};
};
inline qint64 Sum(qint64 left, qint64 right) {
    if ((right > 0 && left > std::numeric_limits<qint64>::max() - right) ||
        (right < 0 && left < std::numeric_limits<qint64>::min() - right)) throw std::overflow_error("Activity aggregate");
    return left + right;
}
/** Full immutable rows are for worker filtering/export. Display entries in
 * `items` may use bounded previews; neither consumer reaches into a QObject or Core. */
struct Snapshot {
    quint64 revision{0};
    int display_unit{0};
    std::shared_ptr<const void> detail_source;
    std::shared_ptr<const void> opening;
    std::shared_ptr<const void> request_context;
    std::shared_ptr<const void> display_context;
    std::function<QString(const QString&)> canonical_address; // Bounded Native address codec, evaluated on worker
    std::function<QString(const QString&)> raw; // Native-only immutable document codec
    std::map<QString, SharedRow> rows;
    std::vector<Entry> items;
    std::unordered_map<QString, int> row_index;
    Measure total{};
    std::map<QString, QString> request_uris;
    QString selected_txid;
    std::shared_ptr<const QVariantMap> selected_details;
    QString selected_raw;
    std::shared_ptr<const QVariantList> detail_inputs, detail_outputs, detail_actions;
    std::shared_ptr<const QVariantList> full_inputs, full_outputs, full_actions, entry_document;
    int transactions{0}, requests{0};
    // Exact immutable predecessor, not a retained history chain. Every full-row
    // change/removal is listed, including fields outside the GUI preview.
    std::weak_ptr<const Snapshot> delta_base;
    std::vector<QString> changed_ids;
    bool statistics_valid{false};
    size_t transformed_rows{0}; // Native work accounting, not a GUI role.
};
struct Hold {
    std::shared_ptr<const Snapshot> snapshot;
    std::shared_ptr<void> hold_guard;
    ~Hold() { snapshot.reset(); hold_guard.reset(); }
};
class Source {
public:
    virtual ~Source() = default;
    virtual std::shared_ptr<const Hold> preparedSnapshot() const = 0;
    virtual std::shared_ptr<walletopening::Session> opening() const = 0;
    virtual activityexport::Files activityFiles() const { return {}; }
    virtual bool activityLoading() const = 0;
    virtual QString activityError() const = 0;
    virtual int activityRowForId(const QString& id) const = 0;
    virtual QList<QMetaObject::Connection> observeActivity(QObject* receiver, std::function<void()> changed) = 0;
};
} // namespace activityview
Q_DECLARE_INTERFACE(activityview::Source, "org.bitcoincore.qt.activitysnapshot/1.0")

#endif // BITCOIN_QML_MODELS_ACTIVITYSNAPSHOT_H
