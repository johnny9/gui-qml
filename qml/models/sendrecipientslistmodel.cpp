// Copyright (c) 2025-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/sendrecipientslistmodel.h>
#include <qml/guithread.h>
#include <qml/models/walletmodel.h>
#include <qml/offguideleter.h>
#include <qml/paymentimportcallbacks.h>
#include <QPointer>
#include <QScopeGuard>
#include <algorithm>
#include <cassert>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <utility>

namespace {
std::atomic<quint64> NEXT_DRAFT{0};
} // namespace

struct SendRecipientsListModel::ImportBridge {
    explicit ImportBridge(senddraft::Limits limits) : draft(limits) {}
    struct Call {
        std::shared_ptr<const int> tag;
        std::shared_ptr<std::atomic_bool> settled;
        paymentimport::Child child;
        std::shared_ptr<std::optional<paymentimport::ChildReply>> outcome;
        bool acknowledging{false};
    };
    std::mutex mutex;
    senddraft::Draft draft;
    quint64 epoch{0}, intent_revision{0};
    paymentimport::DraftTarget imports;
    std::map<paymentimport::CommandKey, Call> calls;
};

SendRecipientsListModel::SendRecipientsListModel(QObject* parent, senddraft::Limits limits)
    : QAbstractListModel(parent), m_wallet(qobject_cast<WalletModel*>(parent)),
      m_limits{std::clamp(limits.recipients, 1, 256)}, m_identity(++NEXT_DRAFT),
      m_draft(m_limits)
{
    auto* initial = createRecipient();
    m_recipients.push_back(initial);
    m_draft.update(initial->draft());
    rebuildSnapshot(/*notify=*/false);
}

SendRecipientsListModel::~SendRecipientsListModel()
{
    close();
    cleanupValues();
}

SendRecipient* SendRecipientsListModel::createRecipient()
{
    auto* recipient = new SendRecipient(m_wallet, this);
    recipient->setImportLock(m_import_pending);
    connectRecipientSignals(recipient);
    if (m_opening) recipient->setOpening(m_opening, m_post);
    return recipient;
}

void SendRecipientsListModel::setOpening(std::shared_ptr<walletopening::Session> opening, guithread::Post post)
{
    if (m_closed || m_import_bridge || (m_opening && m_opening != opening)) return;
    if (!opening) return;
    m_opening = std::move(opening);
    m_post = post ? std::move(post) : guithread::QueuedPost();
    const auto session = m_opening;
    auto bridge = walletopening::DeleteOffGui<ImportBridge>(session, [limits = m_limits] {
        return std::make_unique<ImportBridge>(limits);
    });
    if (!bridge) {
        m_error = tr("Recipient services are unavailable.");
        Q_EMIT validationChanged();
        return;
    }
    m_import_bridge = std::move(bridge);
    syncImportBridge();
    const QPointer<SendRecipientsListModel> guard{this};
    for (auto* recipient : m_recipients) {
        recipient->setOpening(m_opening, m_post);
        if (!guard || m_closed) return;
        m_draft.update(recipient->draft());
    }
    rebuildSnapshot();
}

void SendRecipientsListModel::syncImportBridge()
{
    if (!m_import_bridge) return;
    std::lock_guard lock{m_import_bridge->mutex};
    m_import_bridge->draft = m_draft;
    m_import_bridge->epoch = m_epoch;
    m_import_bridge->intent_revision = m_intent_revision;
}

void SendRecipientsListModel::close()
{
    if (m_closed) return;
    m_owner_closed->store(true);
    for (auto* recipient : m_recipients) recipient->close();
    m_closed = true;
    m_maximum_recipient.clear();
    if (!m_changing_rows) cleanupValues();
}

void SendRecipientsListModel::cleanupValues()
{
    auto detached = std::move(m_recipients);
    m_recipients.clear();
    for (auto* recipient : detached) {
        recipient->close();
        recipient->setParent(nullptr);
        recipient->deleteLater();
    }
    m_snapshot.reset();
    m_import_bridge.reset();
}

std::shared_ptr<const SendRecipientsListModel::DraftSnapshot> SendRecipientsListModel::draftSnapshot() const
{
    return !m_closed && !importPending() ? m_snapshot : nullptr;
}

std::shared_ptr<const paymentimport::TargetCallbacks> SendRecipientsListModel::importTarget(SendRecipient* recipient)
{
    if (m_closed || !m_import_bridge || !m_opening || recipientRow(recipient) < 0) return {};
    const QPointer<SendRecipientsListModel> observer{this};
    const auto bridge = m_import_bridge;
    const auto opening = m_opening;
    const auto closed = m_owner_closed;
    const auto edit_gate = m_import_pending;
    const auto epoch = m_epoch;
    const auto draft_id = m_identity;
    const auto recipient_id = recipient->identity();
    const auto post = guithread::ReliablePost(m_post);
    const auto post_status = [opening](std::shared_ptr<execution::Task> task) -> execution::SubmitResult {
        if (!task) return {execution::Rejection::Invalid};
        if (!opening->updatesOpen()) return {execution::Rejection::Closed};
        const bool accepted = opening->utilityQueue()->post([task = std::move(task)] {
            task->execute();
            task->deliver();
        });
        return {accepted ? execution::Rejection::None : execution::Rejection::Transport};
    };
    const auto notify = [post, observer] {
        try { post([observer] { if (observer && !observer->m_closed) Q_EMIT observer->validationChanged(); }); }
        catch (...) {}
    };
    const auto observe_locked = [opening, closed, edit_gate, epoch, draft_id, recipient_id]
        (const ImportBridge& state, const paymentimport::Inspection* source) {
        paymentimport::Target current{opening->identity(), draft_id, state.intent_revision, recipient_id,
            !closed->load() && opening->available() && state.epoch == epoch, false, false};
        const auto found = state.draft.recipients().find(recipient_id);
        current.compatible = current.available && !edit_gate->load() && found != state.draft.recipients().end();
        if (source && source->kind == paymentimport::Kind::Payment && found != state.draft.recipients().end()) {
            paymentimport::PaymentBatch batch{recipient_id, found->second.revision, found->second.amount_intent_revision,
                source->payment, source->field, false};
            current.conflicts = paymentimport::PreparePaymentBatch(found->second, batch).status == paymentimport::BatchStatus::ReplacementRequired;
            current.matches_request = paymentimport::MatchesPaymentRequest(found->second, source->payment);
        }
        return current;
    };
    const auto dispose = [opening](std::function<void()> work) {
        return opening->cleanupValues(std::move(work));
    };
    const auto submit = [dispose](std::shared_ptr<execution::Task> task) {
        return dispose([task = std::move(task)] {
            task->execute();
            task->deliver();
        });
    };
    const auto erase = [bridge](paymentimport::CommandKey key, const std::shared_ptr<const int>& tag) {
        ImportBridge::Call disposed;
        {
            std::lock_guard lock{bridge->mutex};
            const auto found = bridge->calls.find(key);
            if (found == bridge->calls.end() || found->second.tag != tag) return false;
            disposed = std::move(found->second);
            bridge->calls.erase(found);
        }
        return true;
    };
    const auto query_ack = [bridge, dispose](paymentimport::CommandKey key, paymentimport::Child child,
                                             paymentimport::TargetCallbacks::Completed done,
                                             paymentimport::TargetCallbacks::Failed failed) {
        std::shared_ptr<std::optional<paymentimport::ChildReply>> outcome;
        {
            std::lock_guard lock{bridge->mutex};
            const auto found = bridge->calls.find(key);
            if (found != bridge->calls.end() && found->second.child == child) outcome = found->second.outcome;
        }
        if (!outcome) return execution::SubmitResult{execution::Rejection::Invalid};
        auto task = execution::MakeTask([bridge, child, key, outcome] {
            paymentimport::ChildReply reply{paymentimport::Result{child, paymentimport::Outcome::Unknown, 0, 0}, {}, {}, {}};
            std::optional<paymentimport::ApplyResult> import_result;
            {
                std::lock_guard lock{bridge->mutex};
                import_result = bridge->imports.query(key);
            }
            if (import_result) {
                reply.result = import_result->result;
                reply.applied = *outcome && (*outcome)->applied ? (*outcome)->applied
                    : std::make_shared<const paymentimport::ApplyResult>(*import_result);
            } else if (outcome && *outcome) {
                return **outcome;
            }
            return reply;
        }, std::move(done), std::move(failed));
        return dispose([task = std::move(task)] {
            task->execute();
            task->deliver();
        });
    };
    auto port = std::make_shared<paymentimport::TargetCallbacks>();
    port->opening = opening->identity();
    port->draft = draft_id;
    port->recipient = recipient_id;
    port->observe = [bridge, observe_locked, post_status](auto source, auto done, auto failed) {
        auto task = execution::MakeTask([bridge, observe_locked, source = std::move(source)] {
            std::lock_guard lock{bridge->mutex};
            return observe_locked(*bridge, source.get());
        }, std::move(done), std::move(failed));
        return post_status(std::move(task));
    };
    port->query = query_ack;
    port->acknowledge = [bridge, dispose, erase](paymentimport::CommandKey key, const paymentimport::Child& child) {
        ImportBridge::Call call;
        {
            std::lock_guard lock{bridge->mutex};
            const auto found = bridge->calls.find(key);
            if (found == bridge->calls.end() || found->second.child != child || !found->second.settled->load()) {
                return execution::SubmitResult{execution::Rejection::Invalid};
            }
            if (std::exchange(found->second.acknowledging, true)) return execution::SubmitResult{execution::Rejection::Closed};
            call = found->second;
        }
        const auto submitted = dispose([bridge, erase, key, child, tag = call.tag] {
            if (erase(key, tag)) {
                std::lock_guard lock{bridge->mutex};
                bridge->imports.acknowledge(key, child);
            }
        });
        if (!submitted) {
            std::lock_guard lock{bridge->mutex};
            const auto found = bridge->calls.find(key);
            if (found != bridge->calls.end() && found->second.tag == call.tag) found->second.acknowledging = false;
        }
        return submitted;
    };
    port->dispatch = [bridge, opening, observe_locked, edit_gate, closed, notify, query_ack, submit, erase, post, observer]
        (paymentimport::CommandKey key, paymentimport::Child child, std::shared_ptr<const paymentimport::Inspection> source,
         paymentimport::TargetCallbacks::Completed done, paymentimport::TargetCallbacks::Failed failed) {
        if (!source || source->kind != paymentimport::Kind::Payment || child.kind != paymentimport::ChildKind::Apply ||
            !key.owner || key.child != child.id || closed->load() || !opening->available()) {
            return execution::SubmitResult{execution::Rejection::Invalid};
        }
        bool duplicate{false};
        {
            std::lock_guard lock{bridge->mutex};
            duplicate = bridge->calls.contains(key);
        }
        if (duplicate) return query_ack(key, child, std::move(done), std::move(failed));
        const auto tag = std::make_shared<const int>(0);
        const auto settled = std::make_shared<std::atomic_bool>(false);
        const auto outcome = std::make_shared<std::optional<paymentimport::ChildReply>>();
        const auto discard = [&] { erase(key, tag); };
        bool inserted{false};
        try {
            std::lock_guard lock{bridge->mutex};
            inserted = bridge->calls.emplace(key, ImportBridge::Call{tag, settled, child, outcome}).second;
        } catch (...) { discard(); throw; }
        if (!inserted || closed->load() || edit_gate->exchange(true)) {
            discard();
            return execution::SubmitResult{execution::Rejection::Capacity};
        }
        notify();
        const auto submitted = submit(execution::MakeTask(
            [bridge, opening, observe_locked, edit_gate, closed, source, child, key, notify, settled, outcome, post, observer] {
                const auto completed = qScopeGuard([settled] { settled->store(true); });
                auto recipient_view = walletopening::DeleteOffGui<senddraft::AppliedImport>(opening, [] {
                    return std::make_unique<senddraft::AppliedImport>();
                });
                auto retained = walletopening::DeleteOffGui<paymentimport::ApplyResult>(opening, [] {
                    return std::make_unique<paymentimport::ApplyResult>();
                });
                paymentimport::Target current;
                std::optional<paymentimport::ApplyResult> import_result;
                if (recipient_view && retained) {
                    recipient_view->formatted_address = BitcoinAddress::formattedAddress(source->payment.address);
                    paymentimport::PaymentBatch batch{child.target.recipient, 0, 0, source->payment, source->field, child.replace_existing};
                    std::lock_guard lock{bridge->mutex};
                    current = observe_locked(*bridge, source.get());
                    current.compatible = current.available && !closed->load() &&
                        bridge->draft.recipients().contains(child.target.recipient);
                    import_result = bridge->imports.apply(key, child, std::move(batch), current, bridge->draft);
                    if (import_result && import_result->result.outcome == paymentimport::Outcome::Applied && import_result->recipient_view) {
                        bridge->intent_revision = import_result->result.revision;
                    }
                } else {
                    std::lock_guard lock{bridge->mutex};
                    current = observe_locked(*bridge, source.get());
                }
                paymentimport::ChildReply reply{paymentimport::Result{child, paymentimport::Outcome::Rejected, 0, current.revision}, current, {}, {}};
                const auto retain_outcome = qScopeGuard([&] { *outcome = reply; });
                if (!recipient_view || !retained || !import_result) {
                    edit_gate->store(false);
                    notify();
                    return reply;
                }
                *retained = *import_result;
                reply.result = import_result->result;
                reply.applied = retained;
                if (import_result->result.outcome == paymentimport::Outcome::Applied && import_result->recipient_view) {
                    recipient_view->owner = key.owner;
                    recipient_view->child = child.id;
                    recipient_view->source = child.source;
                    recipient_view->expected_intent = child.target.revision;
                    recipient_view->applied_intent = import_result->result.revision;
                    recipient_view->recipient = *import_result->recipient_view;
                    recipient_view->amount_changed = import_result->amount_changed;
                    recipient_view->private_note_changed = import_result->private_note_changed;
                    try {
                        post([observer, applied = std::move(recipient_view), edit_gate] {
                            if (!observer || !observer->projectImport(*applied)) {
                                edit_gate->store(false);
                            }
                        });
                    } catch (...) {
                        edit_gate->store(false);
                    }
                } else {
                    edit_gate->store(false);
                    notify();
                }
                return reply;
            }, std::move(done), [bridge, outcome, child, key, settled, edit_gate, notify, failed](std::exception_ptr error) {
                bool has_committed{false};
                {
                    std::lock_guard lock{bridge->mutex};
                    has_committed = bridge->imports.query(key).has_value();
                }
                if (!has_committed) {
                    *outcome = paymentimport::ChildReply{
                        paymentimport::Result{child, paymentimport::Outcome::Rejected, 0, child.target.revision}, {}, {}, {}};
                }
                settled->store(true);
                edit_gate->store(false);
                notify();
                if (failed) failed(error);
            }));
        if (!submitted) {
            edit_gate->store(false);
            discard();
            notify();
        }
        return submitted;
    };
    return port;
}

void SendRecipientsListModel::submitRecipient(SendRecipient* recipient, bool notify)
{
    if (m_closed || (importPending() && !m_projecting_import) || recipientRow(recipient) < 0) return;
    auto value = recipient->draft();
    const auto recipient_id = value.recipient_id;
    const auto recipient_revision = value.revision;
    m_draft.update(std::move(value));
    const QPointer<SendRecipientsListModel> guard{this};
    if (notify) {
        Q_EMIT recipientDraftChanged(recipient_id, recipient_revision);
        if (!guard || m_closed) return;
    }
    rebuildSnapshot(notify);
}

void SendRecipientsListModel::rebuildSnapshot(bool notify)
{
    if (m_closed) return;
    const auto revision = ++m_revision;
    auto value = std::make_shared<DraftSnapshot>();
    value->revision = revision;
    value->intent_revision = m_intent_revision;
    value->maximum = m_draft.maximum();
    value->all_valid = !m_draft.recipients().empty();
    std::set<CTxDestination> destinations;
    for (const auto& [recipient_id, recipient] : m_draft.recipients()) {
        if (value->amount_total_valid) {
            if ((recipient.amount > 0 && value->total > std::numeric_limits<CAmount>::max() - recipient.amount) ||
                (recipient.amount < 0 && value->total < std::numeric_limits<CAmount>::min() - recipient.amount)) {
                value->amount_total_valid = false;
            } else {
                value->total += recipient.amount;
            }
        }
        value->positions.emplace(recipient_id, value->recipients.size());
        value->recipients.push_back(recipient);
        if (recipient.address_valid && !destinations.insert(recipient.destination).second) {
            value->duplicate_destinations = true;
        }
        if (!recipient.valid) {
            ++value->invalid_count;
            value->all_valid = false;
            if (value->error.isEmpty()) {
                value->error = !recipient.input_acceptable
                    ? recipient.input_error
                    : m_draft.recipients().size() > 1
                        ? tr("Complete recipient %1 before continuing.").arg(value->recipients.size())
                        : QString{};
            }
        }
    }
    value->amount_total_valid = value->amount_total_valid && MoneyRange(value->total);
    if (value->duplicate_destinations) {
        value->all_valid = false;
        if (value->invalid_count == 0) value->error = tr("Recipient addresses must be unique.");
    }
    if (!value->amount_total_valid) {
        value->all_valid = false;
        value->error = tr("Total amount is outside the valid monetary range.");
    }
    if (value->recipients.empty()) {
        value->error = tr("Enter at least one valid recipient to continue.");
    }
    const bool empty = std::all_of(value->recipients.begin(), value->recipients.end(), [](const auto& recipient) {
        return recipient.address.isEmpty() && !recipient.amount_set && recipient.input_acceptable && recipient.label.isEmpty() &&
               recipient.message.isEmpty() && !recipient.payment_request && recipient.mode == senddraft::AmountMode::Fixed;
    });
    value->state = empty ? senddraft::State::Empty : value->all_valid ? senddraft::State::Ready : senddraft::State::Editing;
    value->total_text = value->amount_total_valid ? BitcoinAmount::satsToBtcString(value->total) : QStringLiteral("—");

    m_snapshot = value;
    m_error = value->error;
    m_totalAmount = value->total;
    syncImportBridge();

    const QPointer<SendRecipientsListModel> guard{this};
    SendRecipient* maximum{nullptr};
    for (auto* recipient : m_recipients) {
        const auto found = value->positions.find(recipient->identity());
        if (found == value->positions.end()) continue;
        const auto& entry = value->recipients[found->second];
        recipient->projectAmountMode(entry.mode);
        if (!guard || m_closed || m_revision != revision) return;
        if (entry.mode == senddraft::AmountMode::Maximum) maximum = recipient;
    }
    if (m_maximum_recipient != maximum) {
        m_maximum_recipient = maximum;
        if (notify) {
            Q_EMIT maximumRecipientChanged();
            if (!guard || m_closed || m_revision != revision) return;
        }
    }
    if (!notify) return;
    Q_EMIT totalAmountChanged();
    if (guard && !m_closed && m_revision == revision) Q_EMIT validationChanged();
}

SendRecipientsListModel::DraftState SendRecipientsListModel::state() const
{
    if (m_closed) return DraftState::Closed;
    if (!m_snapshot) return DraftState::Editing;
    switch (m_snapshot->state) {
    case senddraft::State::Empty: return DraftState::Empty;
    case senddraft::State::Editing: return DraftState::Editing;
    case senddraft::State::Ready: return DraftState::Ready;
    case senddraft::State::Closed: return DraftState::Closed;
    }
    assert(false);
}

void SendRecipientsListModel::recordEdit()
{
    if (m_closed || importPending() || m_projecting_import) return;
    ++m_intent_revision;
    syncImportBridge();
    const QPointer<SendRecipientsListModel> guard{this};
    Q_EMIT draftEdited();
    if (guard && !m_closed) Q_EMIT versionChanged();
}

bool SendRecipientsListModel::clearCommandError()
{
    if (m_command_error.isEmpty()) return !m_closed;
    const QPointer<SendRecipientsListModel> guard{this};
    m_command_error.clear();
    Q_EMIT limitErrorChanged();
    return guard && !m_closed;
}

void SendRecipientsListModel::rejectCommand(const QString& error)
{
    const QPointer<SendRecipientsListModel> guard{this};
    if (m_command_error != error) {
        m_command_error = error;
        Q_EMIT limitErrorChanged();
    }
    if (guard && !m_closed) Q_EMIT commandRejected(error);
}

void SendRecipientsListModel::chooseAmountMode(SendRecipient* recipient, SendRecipient::AmountMode mode)
{
    if (importPending() || m_closed) return;
    if (recipientRow(recipient) < 0) {
        rejectCommand(tr("This recipient no longer belongs to the draft."));
        return;
    }
    if (mode == SendRecipient::AmountMode::Fixed) {
        recipient->chooseFixedAmount();
        return;
    }
    if (mode != SendRecipient::AmountMode::Maximum) {
        rejectCommand(tr("Unknown recipient amount mode."));
        return;
    }
    if (!clearCommandError()) return;
    const QPointer<SendRecipientsListModel> guard{this};
    const auto previous_maximum_id = m_draft.maximum();
    const auto recipient_id = recipient->identity();
    if (!m_draft.recipients().contains(recipient_id)) m_draft.update(recipient->draft());
    m_draft.choose(recipient_id, senddraft::AmountMode::Maximum, recipient->amountEditVersion(), {});
    recordEdit();
    if (!guard || m_closed) return;

    SendRecipient* cleared_previous{nullptr};
    if (previous_maximum_id && previous_maximum_id != recipient_id) {
        for (auto* entry : m_recipients) {
            if (entry->identity() == previous_maximum_id) {
                cleared_previous = entry;
                break;
            }
        }
    }
    if (cleared_previous) {
        cleared_previous->projectAmountMode(senddraft::AmountMode::Fixed);
        if (!guard || m_closed) return;
        cleared_previous->amount()->clear(BitcoinAmount::Origin::Model);
        if (!guard || m_closed) return;
    }
    rebuildSnapshot();
}

void SendRecipientsListModel::removeRecipient(const QString& recipient_id)
{
    if (m_closed) return;
    for (int row{0}; row < count(); ++row) {
        if (m_recipients[static_cast<size_t>(row)]->recipientId() == recipient_id) {
            removeAt(row);
            return;
        }
    }
    rejectCommand(tr("This recipient no longer belongs to the draft."));
}

bool SendRecipientsListModel::projectImport(const senddraft::AppliedImport& value)
{
    if (m_closed || !importPending() || value.expected_intent != m_intent_revision ||
        value.applied_intent != value.expected_intent + 1) {
        return false;
    }
    if (value.owner == m_import_owner && value.child == m_import_child) return false;
    QPointer<SendRecipient> target;
    for (auto* entry : m_recipients) {
        if (entry->identity() == value.recipient.recipient_id) {
            target = entry;
            break;
        }
    }
    if (!target) return false;
    const QPointer<SendRecipientsListModel> guard{this};
    m_import_owner = value.owner;
    m_import_child = value.child;
    m_intent_revision = value.applied_intent;
    m_projecting_import = true;
    SendRecipient* maximum = value.recipient.mode == senddraft::AmountMode::Maximum ? target.data()
        : m_maximum_recipient == target ? nullptr : m_maximum_recipient.data();
    if (m_maximum_recipient != maximum) {
        m_maximum_recipient = maximum;
        Q_EMIT maximumRecipientChanged();
        if (!guard || m_closed) return false;
    }
    m_draft.update(value.recipient);
    if (value.amount_changed) {
        m_draft.choose(value.recipient.recipient_id, senddraft::AmountMode::Fixed, value.recipient.amount_intent_revision, {});
    }
    target->projectImportedPayment(value.recipient, value.formatted_address,
                                   value.amount_changed, value.private_note_changed);
    if (!guard || m_closed) return false;
    m_projecting_import = false;
    // Canonical data and the child result were committed already.
    // This notification invalidates old preparation aliases without creating
    // another draft edit or performing the imported effect again.
    // Keep m_import_pending true across versionChanged() so SendImportController
    // treats this version bump as part of the active import rather than a user edit.
    Q_EMIT draftEdited(); if (!guard || m_closed) return false;
    Q_EMIT versionChanged(); if (!guard || m_closed) return false;
    m_import_pending->store(false);
    rebuildSnapshot();
    return true;
}

int SendRecipientsListModel::rowCount(const QModelIndex& parent) const { return parent.isValid() ? 0 : count(); }

QVariant SendRecipientsListModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.model() != this || index.column() != 0 || index.row() < 0 || index.row() >= count()) return {};
    const auto* recipient = m_recipients[static_cast<size_t>(index.row())];
    switch (role) {
    case RecipientIdRole: return recipient->recipientId();
    case RecipientRole: return QVariant::fromValue(const_cast<SendRecipient*>(recipient));
    case AddressRole: return recipient->address()->ellipsesAddress();
    case LabelRole: return recipient->label();
    case AmountRole: return recipient->amount()->toDisplay();
    case MessageRole: return recipient->message();
    case FormattedAddressRole: return recipient->address()->formattedAddress();
    case AmountUnitLabelRole: return recipient->amount()->unitLabel();
    default: return {};
    }
}

QHash<int, QByteArray> SendRecipientsListModel::roleNames() const
{
    return {{RecipientIdRole, "recipientId"}, {RecipientRole, "recipientObject"}, {AddressRole, "address"},
            {LabelRole, "label"}, {AmountRole, "amount"}, {MessageRole, "message"},
            {FormattedAddressRole, "formattedAddress"}, {AmountUnitLabelRole, "amountUnitLabel"}};
}

QList<SendRecipient*> SendRecipientsListModel::recipients() const
{
    QList<SendRecipient*> list;
    list.reserve(count());
    for (auto* recipient : m_recipients) list.push_back(recipient);
    return list;
}

int SendRecipientsListModel::recipientRow(const SendRecipient* recipient) const
{
    for (size_t i{0}; i < m_recipients.size(); ++i) {
        if (m_recipients[i] == recipient) return static_cast<int>(i);
    }
    return -1;
}

SendRecipient* SendRecipientsListModel::currentRecipient() const
{
    return m_current < 0 || m_current >= count() ? nullptr : m_recipients[static_cast<size_t>(m_current)];
}

void SendRecipientsListModel::connectRecipientSignals(SendRecipient* recipient)
{
    const auto changed = [this, recipient](const QList<int>& roles) {
        const int row = recipientRow(recipient);
        if (m_closed || row < 0) return;
        const auto model_index = index(row);
        Q_EMIT dataChanged(model_index, model_index, roles);
    };
    connect(recipient, &SendRecipient::labelChanged, this, [changed] { changed({LabelRole}); });
    connect(recipient, &SendRecipient::messageChanged, this, [changed] { changed({MessageRole}); });
    connect(recipient->address(), &BitcoinAddress::formattedAddressChanged, this, [changed] { changed({AddressRole, FormattedAddressRole}); });
    connect(recipient->amount(), &BitcoinAmount::amountChanged, this, [changed] { changed({AmountRole}); });
    connect(recipient->amount(), &BitcoinAmount::unitChanged, this, [changed] { changed({AmountRole, AmountUnitLabelRole}); });
    connect(recipient->amount(), &BitcoinAmount::unitChanged, this, [this, recipient] {
        if (!m_syncing_units && !m_closed) synchronizeUnits(recipient->amount()->unit());
    });
    connect(recipient, &SendRecipient::inputEdited, this, &SendRecipientsListModel::recordEdit);
    connect(recipient, &SendRecipient::amountModeRequested, this, [this, recipient](SendRecipient::AmountMode mode) {
        chooseAmountMode(recipient, mode);
    });
    connect(recipient, &SendRecipient::draftChanged, this, [this, recipient] { submitRecipient(recipient); });
}

void SendRecipientsListModel::synchronizeUnits(BitcoinAmount::Unit unit)
{
    if (m_closed) return;
    const QPointer<SendRecipientsListModel> guard{this};
    m_syncing_units = true;
    const auto rows = m_recipients;
    for (auto* recipient : rows) {
        recipient->amount()->setUnit(unit);
        if (!guard) return;
    }
    m_syncing_units = false;
    if (!m_closed) Q_EMIT validationChanged();
}

void SendRecipientsListModel::add()
{
    if (importPending() || m_closed || m_changing_rows) return;
    if (count() >= maximumRecipients()) {
        rejectCommand(tr("Send supports at most %1 recipients.").arg(maximumRecipients()));
        return;
    }
    if (!clearCommandError()) return;
    const QPointer<SendRecipientsListModel> guard{this};
    const auto* previous = currentRecipient();
    const auto unit = previous ? previous->amount()->unit() : BitcoinAmount::Unit::BTC;
    const QPointer<SendRecipient> prepared{createRecipient()};
    bool attached{false};
    const auto discard_unused = qScopeGuard([&] {
        if (!attached && prepared) { prepared->close(); prepared->deleteLater(); }
    });
    if (!guard || m_closed || m_changing_rows || !prepared) return;
    prepared->amount()->setUnit(unit);
    if (!guard || m_closed || m_changing_rows || !prepared) return;
    auto* recipient = prepared.data();
    const int row = count();
    m_changing_rows = true;
    beginInsertRows({}, row, row);
    if (!guard) return;
    m_recipients.push_back(recipient);
    attached = true;
    endInsertRows();
    if (!guard) return;
    m_changing_rows = false;
    if (m_closed) { cleanupValues(); return; }
    recordEdit(); if (!guard || m_closed) return;
    submitRecipient(recipient); if (!guard || m_closed) return;
    Q_EMIT countChanged(); if (!guard || m_closed) return;
    setCurrentIndex(row);
}

void SendRecipientsListModel::setCurrentIndex(int row)
{
    if (m_closed || row < 0 || row >= count() || row == m_current) return;
    m_current = row;
    const QPointer<SendRecipientsListModel> guard{this};
    Q_EMIT currentIndexChanged();
    if (guard) Q_EMIT currentRecipientChanged();
}

void SendRecipientsListModel::next() { setCurrentIndex(m_current + 1); }
void SendRecipientsListModel::prev() { setCurrentIndex(m_current - 1); }
void SendRecipientsListModel::remove() { removeAt(m_current); }

void SendRecipientsListModel::removeAt(int row)
{
    if (importPending() || m_closed || m_changing_rows || count() <= 1 || row < 0 || row >= count()) return;
    if (!clearCommandError()) return;
    auto* previous = currentRecipient();
    const QPointer<SendRecipientsListModel> guard{this};
    m_changing_rows = true;
    beginRemoveRows({}, row, row);
    if (!guard) return;
    auto* removed = m_recipients[static_cast<size_t>(row)];
    m_recipients.erase(m_recipients.begin() + row);
    const auto recipient_id = removed->identity();
    removed->close();
    removed->setParent(nullptr);
    const QPointer<SendRecipient> removed_guard{removed};
    const auto deferred_delete = qScopeGuard([removed_guard] { if (removed_guard) removed_guard->deleteLater(); });
    if (row < m_current || m_current >= count()) --m_current;
    endRemoveRows();
    if (!guard) return;
    m_changing_rows = false;
    if (m_closed) { cleanupValues(); return; }
    recordEdit(); if (!guard || m_closed) return;
    m_draft.remove(recipient_id);
    rebuildSnapshot(); if (!guard || m_closed) return;
    Q_EMIT currentIndexChanged(); if (!guard || m_closed) return;
    if (previous != currentRecipient()) {
        Q_EMIT currentRecipientChanged(); if (!guard || m_closed) return;
    }
    Q_EMIT countChanged();
}

void SendRecipientsListModel::clear()
{
    if (importPending() || m_closed || m_changing_rows) return;
    const QPointer<SendRecipientsListModel> guard{this};
    const QPointer<SendRecipient> prepared{createRecipient()};
    bool attached{false};
    const auto discard_unused = qScopeGuard([&] {
        if (!attached && prepared) { prepared->close(); prepared->deleteLater(); }
    });
    if (!guard || m_closed || m_changing_rows || !prepared) return;
    ++m_epoch;
    std::vector<SendRecipient*> old;
    m_changing_rows = true;
    beginResetModel();
    if (!guard) return;
    if (!m_closed) {
        old = std::move(m_recipients);
        m_recipients.clear();
        m_current = 0;
        m_recipients.push_back(prepared.data());
        attached = true;
        m_draft.clear();
        for (auto* entry : old) {
            entry->close();
            entry->setParent(nullptr);
        }
    }
    endResetModel();
    for (auto* entry : old) entry->deleteLater();
    if (!guard) return;
    m_changing_rows = false;
    if (m_closed) { cleanupValues(); return; }
    recordEdit(); if (!guard || m_closed) return;
    submitRecipient(currentRecipient()); if (!guard || m_closed) return;
    Q_EMIT countChanged(); if (!guard || m_closed) return;
    Q_EMIT currentRecipientChanged(); if (!guard || m_closed) return;
    Q_EMIT currentIndexChanged(); if (!guard || m_closed) return;
    if (m_wallet) m_wallet->clearSelectedCoins();
    if (guard && !m_closed) Q_EMIT listCleared();
}

void SendRecipientsListModel::clearToFront()
{
    if (importPending() || m_closed || m_changing_rows) return;
    const QPointer<SendRecipientsListModel> guard{this};
    if (m_current != 0) {
        m_current = 0;
        Q_EMIT currentRecipientChanged(); if (!guard || m_closed) return;
        Q_EMIT currentIndexChanged(); if (!guard || m_closed) return;
    }
    if (count() <= 1) return;
    recordEdit(); if (!guard || m_closed) return;
    const int last = count() - 1;
    std::vector<QPointer<SendRecipient>> detached;
    detached.reserve(static_cast<size_t>(last));
    const auto deferred_delete = qScopeGuard([&] {
        for (const auto& entry : detached) if (entry) entry->deleteLater();
    });
    m_changing_rows = true;
    beginRemoveRows({}, 1, last);
    if (!guard) return;
    while (count() > 1) {
        auto* removed = m_recipients.back();
        m_recipients.pop_back();
        const auto recipient_id = removed->identity();
        removed->close();
        removed->setParent(nullptr);
        detached.emplace_back(removed);
        m_draft.remove(recipient_id);
    }
    endRemoveRows();
    if (!guard) return;
    m_changing_rows = false;
    if (m_closed) { cleanupValues(); return; }
    rebuildSnapshot(); if (!guard || m_closed) return;
    Q_EMIT countChanged();
}
