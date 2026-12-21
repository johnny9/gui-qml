// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/flowdetailsmodel.h>

#include <qml/flowformat.h>
#include <qml/bitcoinunits.h>
#include <qml/guithread.h>
#include <qml/offguideleter.h>
#include <QSignalBlocker>
#include <stdexcept>
#include <utility>

struct FlowDetailInput {
    QVariantMap flow;
    QVariantList recipients;
    std::shared_ptr<const void> anchor;
    quint64 generation{0};
    int display_unit{0};
};
namespace {
QVariantMap FormatRecipient(QVariantMap entry, int display_unit)
{
    bool valid{false}; const auto value = entry.value("amountSat"); const auto amount = value.toLongLong(&valid);
    if (!valid || value.isNull() || !MoneyRange(amount)) throw std::runtime_error("Reviewed recipient has no valid raw amount");
    const auto unit = QmlBitcoinUnits::fromDisplayUnit(display_unit);
    const QString formatted_amount = QmlBitcoinUnits::formatForDisplay(unit, amount) + QLatin1Char(' ') + QmlBitcoinUnits::label(unit, amount);
    entry["amount"] = formatted_amount;
    return entry;
}
}
struct FlowDetailSnapshot {
    std::shared_ptr<const FlowDetailInput> source;
    QVariantList inputs, outputs, recipients, document;
    quint64 generation{0};
};
FlowDetailRowsModel::FlowDetailRowsModel(Kind kind, std::shared_ptr<const std::atomic_bool> closed, QObject* parent)
    : QAbstractListModel(parent), m_kind(kind), m_closed(std::move(closed)) {}
const QVariantList* FlowDetailRowsModel::values() const
{
    if (*m_closed || !m_snapshot) return nullptr;
    switch (m_kind) {
    case Kind::Inputs: return &m_snapshot->inputs;
    case Kind::Outputs: return &m_snapshot->outputs;
    case Kind::Recipients: return &m_snapshot->recipients;
    case Kind::Document: return &m_snapshot->document;
    }
    return nullptr;
}
int FlowDetailRowsModel::rowCount(const QModelIndex& parent) const
{ const auto* list = values(); return parent.isValid() || !list ? 0 : static_cast<int>(list->size()); }
QVariant FlowDetailRowsModel::data(const QModelIndex& index, int role) const
{
    const auto* list = values();
    return list && index.isValid() && index.model() == this && index.column() == 0 && index.row() >= 0 && index.row() < list->size()
        && (role == Qt::DisplayRole || role == Qt::UserRole) ? list->at(index.row()) : QVariant{};
}
void FlowDetailRowsModel::setSnapshot(std::shared_ptr<const FlowDetailSnapshot> snapshot, bool quiet)
{
    const auto sequence = ++m_sequence;
    if (quiet || m_resetting) { m_snapshot = std::move(snapshot); return; }
    m_resetting = true; const QPointer<FlowDetailRowsModel> guard{this};
    beginResetModel(); if (!guard) return;
    if (*m_closed) { QSignalBlocker blocked{this}; m_snapshot.reset(); m_resetting = false; endResetModel(); return; }
    if (sequence == m_sequence) m_snapshot = std::move(snapshot);
    m_resetting = false; endResetModel();
}
FlowDetailsModel::FlowDetailsModel(QObject* parent) : QObject(parent) {}
FlowDetailsModel::~FlowDetailsModel() { close(); }
void FlowDetailsModel::setServices(guithread::Post publish, execution::AsyncTask::PostWorker submit,
                                   execution::OffGuiDelete hold)
{
    if (*m_closed || m_snapshot_task || !submit || !hold) return;
    m_publish = guithread::ReliablePost(std::move(publish));
    m_hold = std::move(hold);
    m_snapshot_task = std::make_unique<execution::AsyncTask>(submit, std::function<void()>{}, m_publish);
    m_document_task = std::make_unique<execution::AsyncTask>(std::move(submit), std::function<void()>{}, m_publish);
}
void FlowDetailsModel::publishSource(const QVariantMap& flow, const QVariantList& recipients, QObject* context,
                                    quint64 revision, std::shared_ptr<const void> anchor, int display_unit)
{
    if (*m_closed) return;
    if (context && m_context == context && m_revision == revision && !pending() && m_error.isEmpty() &&
        m_snapshot && m_snapshot->source && m_snapshot->source->display_unit == display_unit &&
        m_snapshot->source->flow == flow && m_snapshot->source->recipients == recipients) {
        return;
    }
    const auto generation = ++m_generation;
    const QPointer<FlowDetailsModel> observer{this};
    const QPointer<QObject> context_ref{context};
    const auto flow_copy = QVariantMap{flow};
    const auto recipients_copy = QVariantList(recipients);
    const auto hold = m_hold;
    const auto owns = [observer, context_ref, generation, revision] {
        return observer && !*observer->m_closed && observer->m_generation == generation &&
            observer->m_context == context_ref && observer->m_revision == revision;
    };
    QObject::disconnect(m_context_connection); m_context = context; m_revision = revision;
    if (context) m_context_connection = connect(context, &QObject::destroyed, this, &FlowDetailsModel::clearSource);
    m_snapshot.reset();
    if (m_snapshot_task) m_snapshot_task->discard();
    if (m_document_task) m_document_task->discard();
    ++m_document_generation;
    m_document_error.clear();
    clearRows(false);
    if (!owns()) return;
    auto source = m_snapshot_task && context_ref ? execution::DeleteOffGui<FlowDetailInput>(hold,
        [flow_copy, recipients_copy, anchor = std::move(anchor), generation, display_unit] {
        return std::make_unique<FlowDetailInput>(FlowDetailInput{flow_copy, recipients_copy, anchor, generation, display_unit});
    }) : std::shared_ptr<const FlowDetailInput>{};
    if (!owns()) return;
    m_error.clear();
    if (!source || !m_snapshot_task) {
        m_error = tr("Review details are not available.");
    } else {
        const bool accepted = m_snapshot_task->replace(
            [source, hold] {
                return execution::DeleteOffGui<FlowDetailSnapshot>(hold, [&] {
                    auto result = std::make_unique<FlowDetailSnapshot>();
                    result->source = source;
                    result->generation = source->generation;
                    for (const auto& value : source->flow.value("inputs").toList()) result->inputs.append(BoundedFlowEntry(value.toMap()));
                    for (const auto& value : source->flow.value("outputs").toList()) result->outputs.append(BoundedFlowEntry(value.toMap()));
                    for (const auto& value : source->recipients) result->recipients.append(BoundedFlowEntry(FormatRecipient(value.toMap(), source->display_unit)));
                    return result;
                });
            },
            [this, generation](std::shared_ptr<const FlowDetailSnapshot> snapshot) {
                publishSnapshot(generation, std::move(snapshot));
            },
            [this, generation](std::exception_ptr) {
                publishSnapshot(generation, {});
            });
        if (!owns()) return;
        if (!accepted) m_error = tr("Review details are not available.");
    }
    if (!owns()) return;
    Q_EMIT snapshotChanged();
    if (owns()) Q_EMIT entryDetailsChanged();
}
void FlowDetailsModel::publishSnapshot(quint64 generation, std::shared_ptr<const FlowDetailSnapshot> snapshot)
{
    if (*m_closed || !m_context || generation != m_generation) return;
    if (snapshot && snapshot->generation != m_generation) return;
    if (!snapshot) { m_error = tr("Review details could not be prepared."); Q_EMIT snapshotChanged(); return; }
    m_snapshot = snapshot; m_error.clear();
    const QPointer<FlowDetailsModel> guard{this};
    m_inputs.setSnapshot(snapshot); if (!guard || *m_closed || snapshot->generation != m_generation) return;
    m_outputs.setSnapshot(snapshot); if (!guard || *m_closed || snapshot->generation != m_generation) return;
    m_recipients.setSnapshot(snapshot); if (!guard || *m_closed || snapshot->generation != m_generation) return;
    Q_EMIT snapshotChanged();
}
bool FlowDetailsModel::requestEntryDetails(const QString& side, int row, QObject* expected_context)
{
    if (*m_closed || pending() || !m_snapshot || !m_document_task || !m_context || m_context != expected_context || row < 0) return false;
    const auto source = m_snapshot->source;
    const auto entries = side == "inputs" ? source->flow.value("inputs").toList() : side == "outputs" ? source->flow.value("outputs").toList()
        : side == "recipients" ? source->recipients : QVariantList{};
    if (row >= entries.size()) return false;
    const auto generation = m_generation;
    const auto doc_generation = ++m_document_generation;
    m_document_task->discard();
    m_document_error.clear();
    const QPointer<FlowDetailsModel> guard{this};
    m_document.setSnapshot({});
    if (!guard || *m_closed || generation != m_generation || doc_generation != m_document_generation) return false;
    const bool started = m_document_task->replace(
        [source, side, row, hold = m_hold] {
            return execution::DeleteOffGui<FlowDetailSnapshot>(hold, [&] {
                auto result = std::make_unique<FlowDetailSnapshot>();
                result->source = source;
                result->generation = source->generation;
                const auto full = side == "recipients" ? source->recipients : source->flow.value(side).toList();
                result->document = FlowEntryDocument(side == "recipients"
                    ? QVariant{FormatRecipient(full.at(row).toMap(), source->display_unit)} : full.at(row));
                return result;
            });
        },
        [this, generation, doc_generation](std::shared_ptr<const FlowDetailSnapshot> snapshot) {
            publishDocument(generation, doc_generation, std::move(snapshot));
        },
        [this, generation, doc_generation](std::exception_ptr) {
            publishDocument(generation, doc_generation, {});
        });
    if (!guard || *m_closed || generation != m_generation || doc_generation != m_document_generation) return false;
    if (!started) {
        m_document_error = tr("Entry details could not be loaded. Try again."); Q_EMIT entryDetailsChanged(); return false;
    }
    Q_EMIT entryDetailsChanged(); return true;
}
void FlowDetailsModel::publishDocument(quint64 generation, quint64 doc_generation, std::shared_ptr<const FlowDetailSnapshot> snapshot)
{
    if (*m_closed || !m_context || generation != m_generation || doc_generation != m_document_generation) return;
    if (!snapshot || snapshot->generation != m_generation) m_document_error = tr("Entry details could not be prepared.");
    else {
        m_document_error.clear(); const QPointer<FlowDetailsModel> guard{this}; m_document.setSnapshot(snapshot);
        if (!guard || *m_closed || snapshot->generation != m_generation) return;
    }
    Q_EMIT entryDetailsChanged();
}
void FlowDetailsModel::clearRows(bool quiet)
{
    const QPointer<FlowDetailsModel> guard{this};
    const auto generation = m_generation;
    m_inputs.setSnapshot({}, quiet); if (!guard || generation != m_generation) return;
    m_outputs.setSnapshot({}, quiet); if (!guard || generation != m_generation) return;
    m_recipients.setSnapshot({}, quiet); if (!guard || generation != m_generation) return;
    m_document.setSnapshot({}, quiet);
}
void FlowDetailsModel::clearSource()
{
    if (*m_closed) return;
    const auto generation = ++m_generation;
    ++m_document_generation;
    QObject::disconnect(m_context_connection); m_context = nullptr; m_revision = 0;
    if (m_snapshot_task) m_snapshot_task->discard();
    if (m_document_task) m_document_task->discard();
    m_snapshot.reset(); m_error.clear(); m_document_error.clear();
    const QPointer<FlowDetailsModel> guard{this}; clearRows(false);
    if (!guard || *m_closed || generation != m_generation) return;
    Q_EMIT snapshotChanged(); if (guard && !*m_closed && generation == m_generation) Q_EMIT entryDetailsChanged();
}
void FlowDetailsModel::close()
{
    if (m_closed->exchange(true)) return;
    ++m_generation; ++m_document_generation;
    if (m_snapshot_task) m_snapshot_task->close();
    if (m_document_task) m_document_task->close();
    m_context = nullptr; m_snapshot.reset(); clearRows(true);
}
