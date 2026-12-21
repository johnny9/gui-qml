// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/transactionactivitymodel.h>
#include <key_io.h>
#include <qml/models/backupio.h>
#include <qml/executor.h>
#include <qml/offguideleter.h>
#include <qml/guithread.h>
#include <qml/walletrequests.h>
#include <QPointer>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QClipboard>
#include <limits>
#include <stdexcept>

#include <qml/bitcoinunits.h>
#include <qml/models/transactionflow.h>
#include <qml/models/walletmodel.h>

#include <core_io.h>

#include <QDateTime>

#include <exception>
#include <utility>
#include <vector>

namespace {
using Type = TransactionActivity::Type;
using Direction = TransactionAction::Direction;

int LegacyType(Type type)
{
    switch (type) {
    case Type::Send: return Transaction::SendToAddress;
    case Type::Receive: return Transaction::RecvWithAddress;
    case Type::Mined: return Transaction::Generated;
    case Type::Consolidation:
    case Type::Split:
    case Type::InternalTransfer: return Transaction::SendToSelf;
    default: return Transaction::Other;
    }
}

} // namespace

namespace {
QVariantMap RequestMap(const walletrequests::Record& record)
{
    const auto& display = record.display;
    return {{"requestId", display.id}, {"date", display.date}, {"dateIso", display.date_iso},
        {"address", display.address}, {"addressShort", display.address_short}, {"label", display.label},
        {"message", display.message}, {"noteSelf", display.note}, {"amountSat", qint64(display.amount_sats)},
        {"amountDisplay", display.amount}, {"uri", display.uri}, {"paymentReceived", display.payment_received}};
}
QVariantList RequestsForAddress(const std::shared_ptr<const walletrequests::Snapshot>& history, const QString& address)
{
    QVariantList result;
    if (!history) return result;
    const auto found = history->by_address.find(address);
    if (found != history->by_address.end()) for (const auto id : found->second) if (const auto* record = history->find(id)) result.append(RequestMap(*record));
    return result;
}
}

std::shared_ptr<const QVariantList> ActivityValueListModel::valuesFor(const std::shared_ptr<const activityview::Hold>& snapshot) const
{
    if (!snapshot || !snapshot->snapshot) return {};
    const auto& value = *snapshot->snapshot;
    switch (m_kind) {
    case Kind::Inputs: return value.detail_inputs;
    case Kind::Outputs: return value.detail_outputs;
    case Kind::Actions: return value.detail_actions;
    case Kind::Raw: return {};
    case Kind::EntryDocument: return value.entry_document;
    }
    return {};
}
std::shared_ptr<const QVariantList> ActivityValueListModel::values() const
{
    return valuesFor(m_snapshot);
}
bool ActivityValueListModel::sameValues(const std::shared_ptr<const activityview::Hold>& next) const
{
    if (m_snapshot && next && m_snapshot->snapshot == next->snapshot) return true;
    if (m_kind == Kind::Raw) {
        const QString old_raw = m_snapshot && m_snapshot->snapshot ? m_snapshot->snapshot->selected_raw : QString{};
        const QString new_raw = next && next->snapshot ? next->snapshot->selected_raw : QString{};
        return old_raw == new_raw;
    }
    const auto old_rows = valuesFor(m_snapshot);
    const auto new_rows = valuesFor(next);
    const bool old_empty = !old_rows || old_rows->isEmpty();
    const bool new_empty = !new_rows || new_rows->isEmpty();
    if (old_empty && new_empty) return true;
    return old_rows && new_rows && (old_rows == new_rows || *old_rows == *new_rows);
}
int ActivityValueListModel::rowCount(const QModelIndex& parent) const
{
    if (parent.isValid() || !m_snapshot || !m_snapshot->snapshot) return 0;
    if (m_kind == Kind::Raw) return int((m_snapshot->snapshot->selected_raw.size() + 1023) / 1024);
    const auto rows = values(); return rows ? int(rows->size()) : 0;
}
QVariant ActivityValueListModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= rowCount() || role != Qt::UserRole) return {};
    if (m_kind == Kind::Raw) return m_snapshot->snapshot->selected_raw.mid(qsizetype(index.row()) * 1024, 1024);
    return values()->at(index.row());
}
void ActivityValueListModel::setSnapshot(std::shared_ptr<const activityview::Hold> snapshot, bool quiet)
{
    const auto revision = ++m_revision;
    if (sameValues(snapshot)) { m_snapshot = std::move(snapshot); return; }
    const QPointer<ActivityValueListModel> observer{this};
    if (!quiet) beginResetModel();
    if (!observer) return;
    if (revision == m_revision) m_snapshot = std::move(snapshot);
    if (!quiet) endResetModel();
}

namespace {
bool SameRowInput(const activityreader::Record& a, const activityreader::Record& b)
{
    return a.activity == b.activity && a.labels == b.labels && a.status == b.status && a.depth == b.depth &&
        a.blocks_to_maturity == b.blocks_to_maturity && a.block_height == b.block_height && a.status_known == b.status_known && a.in_mempool == b.in_mempool;
}
bool IsPollOnly(const activityreader::Work& work)
{
    return work.poll && !work.reload && !work.labels && !work.statuses && !work.details && !work.refresh_rows && work.transactions.isEmpty();
}
} // namespace

TransactionActivityModel::TransactionActivityModel(WalletModel* wallet)
    : TransactionActivityModel(wallet, Services{}) {}

TransactionActivityModel::TransactionActivityModel(WalletModel* wallet, Services services)
    : QAbstractListModel(wallet), m_wallet_model(wallet), m_display_unit(wallet->displayUnit()),
      m_opening(wallet->opening()), m_services(std::move(services)),
      m_export_installs(wallet->fileGuard() ? wallet->fileGuard() : std::make_shared<backup::FileGuard>())
{
    m_services.post = guithread::ReliablePost(m_services.post ? std::move(m_services.post) : guithread::QueuedPost());
    if (m_opening) {
        m_read_task = std::make_unique<execution::AsyncTask>(
            m_opening->readPost(), std::function<void()>{}, m_services.post);
        if (auto queue = m_opening->ioQueue() ? m_opening->ioQueue() : m_opening->utilityQueue()) {
            m_project_task = std::make_unique<execution::AsyncTask>(
                std::move(queue), std::function<void()>{}, m_services.post);
        }
    }
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, &TransactionActivityModel::poll);
    if (!m_services.schedule_poll) m_services.schedule_poll = [this](auto delay, auto) { m_timer.start(int(delay.count())); };
    if (!m_services.cancel_poll) m_services.cancel_poll = [this] { m_timer.stop(); };
    connect(wallet, &WalletModel::transactionChanged, this, &TransactionActivityModel::updateTransaction);
    connect(wallet, &WalletModel::addressListChanged, this, [this] {
        ++m_generation; ++m_reader_revisions.labels; m_pending.labels = true; schedule();
    });
    auto* requests = wallet->receiveRequests();
    const auto rebuild = [this] { rebuildRows(); };
    connect(requests, &QAbstractItemModel::modelReset, this, rebuild);
    connect(requests, &QAbstractItemModel::rowsInserted, this, rebuild);
    connect(requests, &QAbstractItemModel::rowsRemoved, this, rebuild);
    connect(requests, &QAbstractItemModel::dataChanged, this, rebuild);
    connect(wallet, &WalletModel::displayUnitChanged, this, &TransactionActivityModel::setDisplayUnit);
    connect(wallet, &WalletModel::walletUnloaded, this, &TransactionActivityModel::stop);
    reload(); armPoll();
}

TransactionActivityModel::~TransactionActivityModel() { m_in_model_update = false; close(); finishClose(); }

int TransactionActivityModel::rowCount(const QModelIndex& parent) const { return parent.isValid() ? 0 : static_cast<int>(m_items.size()); }
QVariant TransactionActivityModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.model() != this || index.column() != 0 || index.row() < 0 || index.row() >= static_cast<int>(m_items.size())) return {};
    return m_items[static_cast<size_t>(index.row())].row->value(role);
}
QHash<int, QByteArray> TransactionActivityModel::roleNames() const { return roles(); }

void TransactionActivityModel::close()
{
    if (std::exchange(m_stopped, true)) return;
    m_services.cancel_poll();
    if (m_read_task) m_read_task->close();
    if (m_project_task) m_project_task->close();
    finishClose();
}
void TransactionActivityModel::finishClose()
{
    if (m_in_model_update) return;
    auto items = std::exchange(m_items, {});
    auto row_index = std::exchange(m_row_index, {});
    auto core_state = std::exchange(m_core_state, {});
    auto published = std::exchange(m_published, {});
    const auto cleanup = m_opening ? m_opening->cleanupQueue() : nullptr;
    execution::DropOffGui(cleanup, std::tuple{std::move(items), std::move(row_index), std::move(core_state), std::move(published)});
}
void TransactionActivityModel::stop()
{
    if (m_stopped) return;
    close(); m_loading = m_poll_only = false;
    Q_EMIT loadingChanged();
}
void TransactionActivityModel::reload()
{
    ++m_generation; ++m_snapshot_generation; ++m_reader_revisions.history;
    m_pending.reload = true; schedule();
}
void TransactionActivityModel::updateTransaction(const QString& txid, int change)
{
    Q_UNUSED(change);
    if (m_stopped) return;
    ++m_generation; ++m_reader_revisions.transactions; m_pending.transactions.insert(txid);
    if (m_pending.transactions.size() > 256) { m_pending.transactions.clear(); m_pending.reload = true; }
    schedule();
}
void TransactionActivityModel::refreshStatuses()
{
    if (!m_stopped) { ++m_reader_revisions.status; m_pending.statuses = true; schedule(); }
}
void TransactionActivityModel::poll()
{
    if (m_stopped) return;
    // A timer tick requests another status check; it is not itself a change to
    // Core state. Keep the captured status revision stable while a read is in
    // flight so repeated ticks coalesce instead of continually invalidating it.
    m_pending.poll = true; schedule(); armPoll();
}
void TransactionActivityModel::armPoll()
{
    if (m_stopped || !m_opening) return;
    const QPointer<TransactionActivityModel> observer{this};
    m_services.schedule_poll(std::chrono::milliseconds{1000}, [observer] { if (observer) observer->poll(); });
}
void TransactionActivityModel::setDisplayUnit(int unit)
{
    if (m_display_unit == unit) return;
    m_display_unit = unit; rebuildRows();
}
void TransactionActivityModel::rebuildRows() { if (!m_stopped) { ++m_snapshot_generation; m_pending.refresh_rows = true; schedule(); } }
void TransactionActivityModel::schedule()
{
    if (m_stopped || m_pending.empty()) return;
    if (!m_opening || !m_opening->available()) {
        m_loading = false; m_poll_only = false; m_load_error = tr("This wallet opening is no longer available."); Q_EMIT loadingChanged(); return;
    }
    const bool next_poll_only = bool(m_published) && (!m_work_pending || m_poll_only) && IsPollOnly(m_pending);
    const bool was_loading = m_loading;
    const bool was_activity_loading = activityLoading();
    const QPointer<TransactionActivityModel> observer{this};
    m_loading = true;
    m_poll_only = next_poll_only;
    if (!was_loading || was_activity_loading != activityLoading()) {
        Q_EMIT loadingChanged();
        if (!observer || m_stopped) return;
    }
    if (m_work_pending || m_scheduled) return;
    m_scheduled = true; QTimer::singleShot(0, this, &TransactionActivityModel::startWork);
}
activityexport::Files activityexport::LocalFiles(std::shared_ptr<backup::FileGuard> guard)
{
    Files files;
    files.inspect = [guard](const QString& path) {
        const auto bytes = path.toUtf8();
        return backup::Screen(backup::Inspect({bytes.constData(), size_t(bytes.size())}, "activity", ".csv"), *guard);
    };
    files.install = [guard = std::move(guard)](const backup::Proposal& target, bool approved, const Files::Producer& producer) {
        return backup::Write(target, approved, producer, *guard);
    };
    return files;
}

activityexport::Files TransactionActivityModel::activityFiles() const
{
    auto files = activityexport::LocalFiles(m_export_installs);
    const std::weak_ptr<walletopening::Session> opening = m_opening;
    files.available = [opening] { const auto session = opening.lock(); return session && session->available(); };
    if (m_opening) files.utility = m_opening->ioQueue();
    return files;
}
void TransactionActivityModel::startWork()
{
    m_scheduled = false;
    if (m_stopped || m_work_pending || m_pending.empty()) return;
    ActiveRun run;
    run.work = std::exchange(m_pending, {});
    run.work.revisions = m_reader_revisions;
    run.poll_only = bool(m_published) && IsPollOnly(run.work);
    run.snapshot_generation = m_snapshot_generation;
    run.revision = ++m_work_revision;
    m_work_pending = true;
    m_poll_only = run.poll_only;

    if (!m_opening || !m_opening->available() || !m_opening->updatesOpen()) {
        onWorkFailed(run, tr("This wallet opening is no longer available."));
        return;
    }
    const bool history_loaded = m_core_state && m_core_state->history_loaded;
    if (!history_loaded) run.work.reload = true;
    const bool needs_read = run.work.reload || run.work.labels || run.work.statuses || run.work.poll || !run.work.transactions.isEmpty();
    if (!needs_read) {
        launchProjection(std::move(run), m_core_state, /*skip_unchanged=*/false);
        return;
    }
    if (!m_read_task) {
        onWorkFailed(run, tr("Wallet activity could not be loaded. Try again."));
        return;
    }
    run.native_revision = m_opening->transactionRevision();
    const auto input_core = m_core_state;
    const auto work = run.work;
    const auto native_revision = run.native_revision;
    const bool accepted = m_read_task->tryRun(
        [opening = m_opening, input_core, work, native_revision](const std::atomic_bool& cancel) {
            auto result = opening->readOnStrand([&](interfaces::Wallet& wallet) {
                Snapshot base = input_core ? *input_core : Snapshot{};
                return std::make_shared<const Snapshot>(
                    activityreader::Reader::read(wallet, std::move(base), work, cancel, native_revision));
            });
            if (!result) throw execution::NotStarted{execution::NotStarted::Cause::Cancelled};
            return std::move(*result);
        },
        [this, run](std::shared_ptr<const Snapshot> result) mutable {
            onReadDone(std::move(run), std::move(result));
        },
        [this, run](std::exception_ptr) {
            onWorkFailed(run, tr("Wallet activity could not be loaded. Try again."));
        });
    if (!accepted && !m_stopped) {
        onWorkFailed(run, tr("Wallet activity could not be loaded. Try again."));
    }
}

void TransactionActivityModel::onReadDone(ActiveRun run, std::shared_ptr<const Snapshot> core_result)
{
    if (m_stopped || (m_opening && !m_opening->updatesOpen())) return;
    const quint64 native_revision = core_result ? core_result->transaction_revision : run.native_revision;
    const bool native_snapshot_changed = m_opening && native_revision != m_opening->transactionRevision();
    if (run.work.supersededBy(m_reader_revisions) || native_snapshot_changed) {
        m_pending.merge(run.work);
        if (native_snapshot_changed) m_pending.reload = true;
        m_work_pending = false;
        m_loading = true;
        m_poll_only = bool(m_published) && IsPollOnly(m_pending);
        schedule();
        return;
    }
    auto prev_core = std::exchange(m_core_state, core_result);
    execution::DropOffGui(m_opening ? m_opening->cleanupQueue() : nullptr, std::move(prev_core));
    if (run.snapshot_generation != m_snapshot_generation) {
        m_pending.refresh_rows = true;
        m_work_pending = false;
        schedule();
        return;
    }
    launchProjection(std::move(run), std::move(core_result), /*skip_unchanged=*/true);
}

void TransactionActivityModel::launchProjection(ActiveRun run, std::shared_ptr<const Snapshot> core_result, bool skip_unchanged)
{
    if (m_stopped || (m_opening && !m_opening->updatesOpen())) return;
    if (skip_unchanged && core_result && !core_result->rows_changed && !run.work.refresh_rows && m_published) {
        applySnapshot(m_published->snapshot);
        return;
    }
    if (!m_project_task) {
        onWorkFailed(run, tr("Activity could not be updated. Try again."));
        return;
    }
    ProjectInput input;
    input.core = std::move(core_result);
    input.previous = m_published;
    input.requests = m_wallet_model->receiveRequests()->snapshot();
    input.opening = m_opening->identity();
    input.unit = m_display_unit;
    input.revision = run.revision;
    const bool accepted = m_project_task->tryRun(
        [input = std::move(input)](const std::atomic_bool& cancel) {
            return projectSnapshot(input, cancel);
        },
        [this, run](std::shared_ptr<const activityview::Snapshot> view) {
            if (m_stopped || (m_opening && !m_opening->updatesOpen())) return;
            if (run.work.supersededBy(m_reader_revisions)) {
                m_pending.merge(run.work);
                m_work_pending = false;
                m_loading = true;
                m_poll_only = bool(m_published) && IsPollOnly(m_pending);
                schedule();
                return;
            }
            if (run.snapshot_generation != m_snapshot_generation) {
                m_pending.refresh_rows = true;
                m_work_pending = false;
                schedule();
                return;
            }
            applySnapshot(std::move(view));
        },
        [this, run](std::exception_ptr) {
            onWorkFailed(run, tr("Activity could not be updated. Try again."));
        });
    if (!accepted && !m_stopped) {
        onWorkFailed(run, tr("Activity could not be updated. Try again."));
    }
}

void TransactionActivityModel::onWorkFailed(const ActiveRun& run, QString error)
{
    if (m_stopped || (m_opening && !m_opening->updatesOpen())) return;
    const bool native_snapshot_changed = m_opening && run.native_revision != m_opening->transactionRevision();
    if (run.work.supersededBy(m_reader_revisions) || native_snapshot_changed) {
        m_pending.merge(run.work);
        if (native_snapshot_changed) m_pending.reload = true;
        m_work_pending = false;
        m_loading = true;
        m_poll_only = bool(m_published) && IsPollOnly(m_pending);
        schedule();
        return;
    }
    if (run.snapshot_generation != m_snapshot_generation) {
        m_pending.merge(run.work);
        m_pending.refresh_rows = true;
        m_work_pending = false;
        schedule();
        return;
    }
    const bool newer = !m_pending.empty();
    m_pending.merge(run.work);
    m_load_error = std::move(error);
    m_loading = false;
    m_poll_only = false;
    m_work_pending = false;
    const QPointer<TransactionActivityModel> observer{this};
    Q_EMIT loadingChanged();
    if (observer && !m_stopped && newer) schedule();
}

std::shared_ptr<const activityview::Snapshot> TransactionActivityModel::projectSnapshot(
    const ProjectInput& input, const std::atomic_bool& cancel)
{
    if (cancel.load()) return {};
    auto building = std::make_shared<activityview::Snapshot>();
    building->display_unit = input.unit;
    building->detail_source = std::make_shared<DetailSource>(DetailSource{input.core, input.requests});
    building->revision = input.revision;
    building->opening = input.opening;
    if (input.previous && input.previous->snapshot) {
        building->delta_base = input.previous->snapshot;
        building->rows = input.previous->snapshot->rows;
    }
    building->canonical_address = [](const QString& search) {
        auto compact = search; compact.remove(QLatin1Char(' '));
        return IsValidDestination(DecodeDestination(compact.toStdString())) ? compact : search;
    };
    building->raw = [snapshot = input.core](const QString& txid) {
        if (!snapshot) return QString{};
        const auto found = snapshot->records.constFind(txid);
        return found != snapshot->records.cend() && found->transaction ? QString::fromStdString(EncodeHexTx(*found->transaction)) : QString{};
    };

    QMap<QString, QVariantList> request_matches;
    if (input.requests) {
        for (const auto& request : input.requests->records) {
            if (cancel.load()) return {};
            request_matches[request->display.address].append(RequestMap(*request));
            if (!request->display.payment_received) building->request_uris.emplace(request->display.id, request->display.uri);
        }
    }
    building->request_context = std::make_shared<const QMap<QString, QVariantList>>(request_matches);

    QSet<QString> fulfilled;
    const auto basis = input.previous && input.previous->snapshot->detail_source
        ? std::static_pointer_cast<const DetailSource>(input.previous->snapshot->detail_source) : nullptr;
    const auto prior = input.previous && input.previous->snapshot->request_context
        ? std::static_pointer_cast<const QMap<QString, QVariantList>>(input.previous->snapshot->request_context) : nullptr;
    if (input.core) {
        for (auto it = input.core->records.cbegin(); it != input.core->records.cend(); ++it) {
            if (cancel.load()) return {};
            const auto& record = it.value();
            const QString id = QStringLiteral("tx:") + record.activity.txid;
            const auto cached = building->rows.find(id);
            bool reuse{false};
            if (basis && basis->core && input.previous->snapshot->display_unit == input.unit && cached != building->rows.end()) {
                const auto old = basis->core->records.constFind(record.activity.txid);
                reuse = old != basis->core->records.cend() && SameRowInput(old.value(), record);
                if (reuse && basis->requests != input.requests) {
                    reuse = bool(prior);
                    if (prior) for (const auto& action : record.activity.actions) {
                        if (action.output_index >= 0 && action.direction != Direction::Send && action.amount > 0 &&
                            prior->value(action.address) != request_matches.value(action.address)) { reuse = false; break; }
                    }
                }
            }
            if (reuse) {
                if (cached->second->value(StatusKnownRole).toBool() && !cached->second->value(IsInactiveRole).toBool())
                    for (const auto& request : cached->second->value(PaymentRequestsRole).toList()) fulfilled.insert(request.toMap().value("requestId").toString());
            } else {
                const auto value = buildTransactionRow(record, request_matches, input.unit, fulfilled);
                ++building->transformed_rows;
                if (cached == building->rows.end() || *cached->second != value.second) {
                    building->rows.insert_or_assign(value.first, std::make_shared<const Row>(value.second));
                    building->changed_ids.push_back(value.first);
                }
            }
        }
    }

    if (input.requests) {
        for (const auto& request : input.requests->records) {
            if (cancel.load()) return {};
            const auto row = buildRequestRow(RequestMap(*request), input.unit, fulfilled);
            if (row) {
                const auto cached = building->rows.find(row->first);
                if (cached == building->rows.end() || *cached->second != row->second) {
                    building->rows.insert_or_assign(row->first, std::make_shared<const Row>(row->second));
                    building->changed_ids.push_back(row->first); ++building->transformed_rows;
                }
            }
        }
    }

    for (auto it = building->rows.begin(); it != building->rows.end(); ) {
        if (cancel.load()) return {};
        const auto& id = it->first;
        const auto& full = it->second;
        bool kept{true};
        if (full->value(IsPendingRequestRole).toBool()) {
            bool valid{false}; const auto request_id = full->value(RequestIdRole).toString(); const auto number = request_id.toLongLong(&valid);
            kept = valid && input.requests && input.requests->find(number) && !fulfilled.contains(request_id);
        } else kept = input.core && input.core->records.contains(full->value(TxidRole).toString());
        if (!kept) {
            building->changed_ids.push_back(id);
            it = building->rows.erase(it);
            continue;
        }
        if (full->value(IsPendingRequestRole).toBool()) ++building->requests;
        else ++building->transactions;
        ++it;
    }

    building->items.reserve(building->rows.size());
    building->row_index.reserve(building->rows.size());
    const auto* prev_snap = input.previous ? input.previous->snapshot.get() : nullptr;
    for (const auto& [id, full] : building->rows) {
        if (cancel.load()) return {};
        activityview::SharedRow row;
        if (prev_snap) {
            const auto old = prev_snap->rows.find(id);
            const auto old_idx = prev_snap->row_index.find(id);
            if (old != prev_snap->rows.end() && old->second == full &&
                old_idx != prev_snap->row_index.end() &&
                old_idx->second >= 0 && static_cast<size_t>(old_idx->second) < prev_snap->items.size()) {
                row = prev_snap->items[static_cast<size_t>(old_idx->second)].row;
            }
        }
        if (!row) row = std::make_shared<const Row>(displayRow(*full));
        const auto amount = full->value(NetAmountSatRole).toLongLong();
        const bool request = full->value(IsPendingRequestRole).toBool();
        if (request) ++building->total.requests;
        else ++building->total.transactions;
        if (!request && full->value(IsPendingRole).toBool()) {
            building->total.pending = activityview::Sum(building->total.pending, amount);
        }
        const qint64 magnitude = amount == std::numeric_limits<qint64>::min()
            ? std::numeric_limits<qint64>::max() : amount < 0 ? -amount : amount;
        building->total.maximum = std::max(building->total.maximum, magnitude);
        building->row_index.emplace(id, static_cast<int>(building->items.size()));
        building->items.push_back({id, std::move(row)});
    }

    if (cancel.load()) return {};
    building->statistics_valid = true;
    return building;
}

void TransactionActivityModel::applySnapshot(std::shared_ptr<const activityview::Snapshot> view)
{
    if (m_stopped || (m_opening && !m_opening->updatesOpen())) return;
    const QPointer<TransactionActivityModel> observer{this};
    const bool snapshot_changed = !m_published || m_published->snapshot != view;
    const int old_tx_count = m_transaction_count;
    const int old_req_count = m_request_count;
    const int old_row_count = static_cast<int>(m_items.size());
    const auto rebuild_index = [this] {
        m_row_index.clear();
        m_row_index.reserve(m_items.size());
        for (int i = 0; i < static_cast<int>(m_items.size()); ++i) {
            m_row_index.emplace(m_items[static_cast<size_t>(i)].id, i);
        }
    };
    const auto apply_delta = [this](const activityview::Entry& entry, int sign) {
        if (entry.row->value(IsPendingRequestRole).toBool()) m_request_count += sign;
        else m_transaction_count += sign;
    };

    if (snapshot_changed && view) {
        const auto& next = view->items;
        if (m_items.empty() && !next.empty()) {
            m_in_model_update = true;
            beginInsertRows({}, 0, static_cast<int>(next.size()) - 1);
            if (!observer) return;
            m_items = next;
            m_row_index = view->row_index;
            m_transaction_count = view->transactions;
            m_request_count = view->requests;
            endInsertRows();
            if (!observer) return;
            m_in_model_update = false;
            if (m_stopped) { finishClose(); return; }
        } else if (next.empty() && !m_items.empty()) {
            m_in_model_update = true;
            beginRemoveRows({}, 0, static_cast<int>(m_items.size()) - 1);
            if (!observer) return;
            m_items.clear();
            m_row_index.clear();
            m_transaction_count = 0;
            m_request_count = 0;
            endRemoveRows();
            if (!observer) return;
            m_in_model_update = false;
            if (m_stopped) { finishClose(); return; }
        } else {
            // Both m_items and next are sorted ascending by id.
            std::vector<std::pair<int, int>> remove_ranges;
            {
                size_t i = 0, j = 0;
                while (i < m_items.size()) {
                    while (j < next.size() && next[j].id < m_items[i].id) ++j;
                    if (j < next.size() && next[j].id == m_items[i].id) { ++i; ++j; }
                    else {
                        const int start = static_cast<int>(i);
                        while (i < m_items.size() && (j >= next.size() || m_items[i].id < next[j].id)) ++i;
                        remove_ranges.emplace_back(start, static_cast<int>(i) - 1);
                    }
                }
            }
            for (auto it = remove_ranges.rbegin(); it != remove_ranges.rend(); ++it) {
                m_in_model_update = true;
                beginRemoveRows({}, it->first, it->second);
                if (!observer) return;
                for (int r = it->first; r <= it->second; ++r) apply_delta(m_items[static_cast<size_t>(r)], -1);
                m_items.erase(m_items.begin() + it->first, m_items.begin() + it->second + 1);
                rebuild_index();
                endRemoveRows();
                if (!observer) return;
                m_in_model_update = false;
                if (m_stopped) { finishClose(); return; }
            }

            size_t i = 0, j = 0;
            while (j < next.size()) {
                if (i == m_items.size() || next[j].id < m_items[i].id) {
                    const size_t j_start = j;
                    while (j < next.size() && (i == m_items.size() || next[j].id < m_items[i].id)) ++j;
                    const int count_added = static_cast<int>(j - j_start);
                    const int pos = static_cast<int>(i);
                    m_in_model_update = true;
                    beginInsertRows({}, pos, pos + count_added - 1);
                    if (!observer) return;
                    for (size_t k = j_start; k < j; ++k) apply_delta(next[k], +1);
                    m_items.insert(m_items.begin() + pos, next.begin() + static_cast<ptrdiff_t>(j_start), next.begin() + static_cast<ptrdiff_t>(j));
                    rebuild_index();
                    endInsertRows();
                    if (!observer) return;
                    m_in_model_update = false;
                    if (m_stopped) { finishClose(); return; }
                    i += static_cast<size_t>(count_added);
                } else {
                    if (m_items[i].row != next[j].row && *m_items[i].row != *next[j].row) {
                        QList<int> changed;
                        const auto& prev_row = *m_items[i].row;
                        const auto& next_row = *next[j].row;
                        for (auto role = next_row.cbegin(); role != next_row.cend(); ++role) {
                            if (prev_row.value(role.key()) != role.value()) changed.append(role.key());
                        }
                        m_items[i].row = next[j].row;
                        m_in_model_update = true;
                        Q_EMIT dataChanged(index(static_cast<int>(i)), index(static_cast<int>(i)), changed);
                        if (!observer) return;
                        m_in_model_update = false;
                        if (m_stopped) { finishClose(); return; }
                    } else {
                        m_items[i].row = next[j].row;
                    }
                    ++i;
                    ++j;
                }
            }
            m_transaction_count = view->transactions;
            m_request_count = view->requests;
        }
    }
    const bool counts_changed = m_transaction_count != old_tx_count || m_request_count != old_req_count || static_cast<int>(m_items.size()) != old_row_count;
    const bool had_error = !m_load_error.isEmpty();
    const bool was_loading = m_loading;
    const bool was_activity_loading = activityLoading();
    const bool was_initial_loading = initialLoading();
    auto hold = std::make_shared<activityview::Hold>(); hold->snapshot = view;
    auto prev_published = std::exchange(m_published, std::move(hold));
    const auto cleanup = m_opening ? m_opening->cleanupQueue() : nullptr;
    execution::DropOffGui(cleanup, std::move(prev_published));
    if (!observer || m_stopped) return;
    m_work_pending = false; m_load_error.clear();
    m_loading = !m_pending.empty();
    m_poll_only = m_loading && bool(m_published) && IsPollOnly(m_pending);
    if (counts_changed) Q_EMIT countChanged();
    if (!observer || m_stopped) return;
    if (snapshot_changed) {
        Q_EMIT snapshotChanged();
        if (!observer || m_stopped) return;
    }
    if (was_loading != m_loading || was_activity_loading != activityLoading() || was_initial_loading != initialLoading() || had_error) {
        Q_EMIT loadingChanged();
        if (!observer || m_stopped) return;
    }
    schedule();
}
QString TransactionActivityModel::paymentRequestUri(const QString& id) const
{
    if (!m_published || !m_published->snapshot || m_wallet_model->receiveRequestRefreshPending()) return {};
    const auto found = m_published->snapshot->request_uris.find(id);
    return found == m_published->snapshot->request_uris.end() ? QString{} : found->second;
}

QHash<int, QByteArray> TransactionActivityModel::roles()
{
    return {
        {AddressRole, "address"}, {AmountRole, "amount"},
        {DateTimeRole, "date"}, {DepthRole, "depth"},
        {LabelRole, "label"}, {StatusRole, "status"},
        {TypeRole, "type"}, {TxidRole, "txid"},
        {CanBumpRole, "canBump"}, {PaymentRequestCountRole, "paymentRequestCount"}, {PreviewLimitedRole, "previewLimited"}, {ReplacesTxidRole, "replacesTxid"},
        {ReplacedByTxidRole, "replacedByTxid"}, {TimestampRole, "timestamp"},
        {IsPendingRequestRole, "isPendingRequest"}, {RequestIdRole, "requestId"},
        {NetAmountSatRole, "netAmountSat"},
        {IdRole, "activityId"}, {ActivityTypeRole, "activityType"},
        {ActionsRole, "actions"}, {ActionCountRole, "actionCount"},
        {WalletDebitSatRole, "walletDebitSat"}, {WalletCreditSatRole, "walletCreditSat"},
        {FeeSatRole, "feeSat"}, {FeeKnownRole, "feeKnown"},
        {StatusKnownRole, "statusKnown"}, {IsPendingRole, "isPending"},
        {IsInactiveRole, "isInactive"}, {PaymentRequestsRole, "paymentRequests"},
        {HasPaymentRequestRole, "hasPaymentRequest"}, {SearchTextRole, "searchText"},
        {BlocksToMaturityRole, "blocksToMaturity"},
    };
}


std::pair<QString, TransactionActivityModel::Row> TransactionActivityModel::buildTransactionRow(
    const Record& record, const QMap<QString, QVariantList>& requests_by_address, int unit, QSet<QString>& fulfilled)
{
        const auto& tx = record.activity;
        // Replacement metadata is historical. An original transaction that
        // subsequently confirms, or a reorg returns to the mempool, is active
        // even if the marker is still stored. A depth-zero transaction outside
        // the mempool (an evicted replacement, an expired payment or history
        // the node has not synced) is not pending (#1072).
        const bool unrelayed = record.status_known && record.depth == 0 && !record.in_mempool;
        const bool replaced = !tx.replaced_by_txid.isEmpty() && (!record.status_known || record.depth < 0 || unrelayed);
        const bool inactive = replaced || unrelayed || (record.status_known &&
            (record.status == Transaction::Conflicted || record.status == Transaction::Abandoned || record.status == Transaction::NotAccepted));
        QVariantList actions;
        QVariantList requests;
        QSet<QString> request_ids;
        QStringList search{tx.txid};
        for (size_t i = 0; i < tx.actions.size(); ++i) {
            const auto& action = tx.actions[i];
            const bool receive = action.direction == Direction::Receive;
            // Associate requests with owned outputs, never an external send or
            // the aggregate wallet-input contribution of a mixed transaction.
            const QVariantList matches = action.output_index >= 0 && action.direction != Direction::Send && action.amount > 0
                ? requests_by_address.value(action.address) : QVariantList{};
            // A request's public Name is not a private activity note. An
            // associated request owns the note, including an intentionally
            // empty one; never fall back to its name. Without a request the
            // address label, which is the private note since #932, is shown
            // for payments received as well as sent (#1135).
            const QString label = !matches.isEmpty() ? matches.first().toMap().value("noteSelf").toString()
                : record.labels.at(i);
            for (const auto& match : matches) {
                const auto request = match.toMap();
                const QString id = request.value("requestId").toString();
                if (!request_ids.contains(id)) {
                    request_ids.insert(id);
                    requests.append(match);
                    search << request.value("label").toString() << request.value("message").toString()
                           << request.value("noteSelf").toString();
                }
                if (record.status_known && !inactive) fulfilled.insert(id);
            }
            QVariantList inputs;
            for (const auto& input : action.inputs) {
                inputs.append(QVariantMap{{"txid", QString::fromStdString(input.hash.ToString())}, {"outputIndex", input.n}});
            }
            actions.append(QVariantMap{
                {"actionId", action.id}, {"direction", static_cast<int>(action.direction)},
                {"source", static_cast<int>(action.source)}, {"outputIndex", action.output_index},
                {"inputs", inputs}, {"address", action.address}, {"label", label},
                {"amountKnown", true}, {"amountSat", qint64(action.amount)},
                {"amount", formatAmount(action.amount, receive, unit)},
                {"paymentRequests", matches}, {"hasPaymentRequest", !matches.isEmpty()},
            });
            search << action.address << label << record.labels.at(i);
        }
        const bool single = actions.size() == 1;
        const QVariantMap first = single ? actions.first().toMap() : QVariantMap{};
        const QString label = single ? first.value("label").toString() : QString{};
        search << label;
        const QString id = QStringLiteral("tx:") + tx.txid;
        return {id, Row{
            {IdRole, id}, {TxidRole, tx.txid}, {LabelRole, label},
            {AddressRole, single ? first.value("address") : QVariant{QString{}}},
            {TimestampRole, tx.timestamp},
            {DateTimeRole, QDateTime::fromSecsSinceEpoch(tx.timestamp)},
            {NetAmountSatRole, qint64(tx.walletImpact())},
            {AmountRole, formatAmount(tx.walletImpact(), tx.walletImpact() > 0, unit)},
            {TypeRole, LegacyType(tx.type)}, {ActivityTypeRole, static_cast<int>(tx.type)},
            {DepthRole, record.depth}, {StatusRole, record.status},
            {StatusKnownRole, record.status_known}, {BlocksToMaturityRole, record.blocks_to_maturity},
            {CanBumpRole, false}, {IsInactiveRole, inactive},
            {ReplacesTxidRole, tx.replaces_txid}, {ReplacedByTxidRole, tx.replaced_by_txid},
            {IsPendingRole, record.status_known && !inactive && record.depth == 0},
            {IsPendingRequestRole, false}, {RequestIdRole, QString{}},
            {WalletDebitSatRole, qint64(tx.wallet_debit)}, {WalletCreditSatRole, qint64(tx.wallet_credit)},
            {FeeKnownRole, tx.fee.has_value()}, {FeeSatRole, tx.fee ? QVariant{qint64(*tx.fee)} : QVariant{}},
            {ActionsRole, actions}, {ActionCountRole, actions.size()},
            {PaymentRequestsRole, requests}, {HasPaymentRequestRole, !requests.isEmpty()},
            {SearchTextRole, search.join(QLatin1Char('\n'))},
        }};

}
std::optional<std::pair<QString, TransactionActivityModel::Row>> TransactionActivityModel::buildRequestRow(
    const QVariantMap& request, int unit, const QSet<QString>& fulfilled)
{
            const QString request_id = request.value("requestId").toString();
            if (fulfilled.contains(request_id)) return std::nullopt;
            const QString id = QStringLiteral("request:") + request_id;
            const QString address = request.value("address").toString();
            const QString label = request.value("noteSelf").toString();
            const auto date = QDateTime::fromString(request.value("dateIso").toString(), Qt::ISODate);
            const qint64 amount = request.value("amountSat").toLongLong();
            return std::pair<QString, Row>{id, Row{
                {IdRole, id}, {TxidRole, QString{}}, {RequestIdRole, request_id},
                {AddressRole, address}, {LabelRole, label},
                {TimestampRole, date.toSecsSinceEpoch()}, {DateTimeRole, date.toLocalTime()},
                {AmountRole, formatAmount(amount, false, unit)}, {NetAmountSatRole, amount},
                {IsPendingRequestRole, true}, {IsPendingRole, true}, {IsInactiveRole, false},
                {TypeRole, int(Transaction::RecvWithAddress)}, {ActivityTypeRole, int(Receive)},
                {DepthRole, 0}, {StatusRole, int(Transaction::Unconfirmed)}, {StatusKnownRole, false},
                {CanBumpRole, false}, {FeeKnownRole, false},
                {BlocksToMaturityRole, 0},
                {ReplacesTxidRole, QString{}}, {ReplacedByTxidRole, QString{}},
                {ActionsRole, QVariantList{}}, {ActionCountRole, 0},
                {PaymentRequestsRole, QVariantList{request}}, {HasPaymentRequestRole, true},
                {SearchTextRole, QStringList{address, label, request.value("label").toString(), request.value("message").toString()}.join(QLatin1Char('\n'))},
            }};
}

void TransactionActivityModel::prepareDetails(activityview::Snapshot& view, QVariantMap details, int unit, const Row& original_row)
{
    const auto bounded = BoundedFlowEntry;
    auto flow = details.value("flow").toMap();
    flow["summary"] = FormatTransactionFlow(flow);
    view.full_inputs = std::make_shared<const QVariantList>(flow.value("inputs").toList());
    view.full_outputs = std::make_shared<const QVariantList>(flow.value("outputs").toList());
    view.full_actions = std::make_shared<const QVariantList>(original_row.value(ActionsRole).toList());
    for (const auto& side : {QStringLiteral("inputs"), QStringLiteral("outputs")}) {
        const auto full = flow.value(side).toList();
        auto values = std::make_shared<QVariantList>();
        values->reserve(full.size());
        for (const auto& entry : full) values->append(bounded(entry.toMap()));
        if (side == QLatin1String("inputs")) view.detail_inputs = values;
        else view.detail_outputs = values;
        QVariantList graph;
        for (int i = 0; i < std::min(15, int(values->size())); ++i) graph.append(values->at(i));
        if (values->size() > 15) {
            bool known{true}; CAmount amount{0};
            for (int i = 15; i < values->size(); ++i) {
                const auto entry = values->at(i).toMap();
                known &= entry.value("amountKnown").toBool();
                if (!known) continue;
                const auto value = entry.value("amountSat").toLongLong();
                if (value < 0 || amount > std::numeric_limits<CAmount>::max() - value) throw std::runtime_error("Activity graph amount is outside the supported range");
                amount += value;
            }
            const bool input = side == QLatin1String("inputs");
            graph.append(QVariantMap{{"id", input ? "remaining-inputs" : "remaining-outputs"},
                {"kind", input ? "input-group" : "output-group"},
                {"label", input ? tr("%1 other inputs").arg(values->size() - 15) : tr("%1 other outputs").arg(values->size() - 15)},
                {"amountKnown", known}, {"amountSat", known ? QVariant{qint64(amount)} : QVariant{}},
                {"amount", known ? formatAmount(amount, false, unit) : QString{}},
                {"ownership", "mixed"}, {"outputCount", values->size() - 15}, {"inputCount", values->size() - 15}});
        }
        flow[side] = graph;
        flow[side + QStringLiteral("ListedCount")] = values->size();
    }
    const auto& actions = *view.full_actions;
    auto action_values = std::make_shared<QVariantList>();
    for (const auto& action : actions) {
        const Row single{{ActionsRole, QVariantList{action}}};
        action_values->append(displayRow(single).value(ActionsRole).toList().front());
    }
    view.detail_actions = std::move(action_values);
    flow["previewLimited"] = (view.detail_inputs && view.detail_inputs->size() > 15) || (view.detail_outputs && view.detail_outputs->size() > 15);
    details["flow"] = flow;
    view.selected_details = std::make_shared<const QVariantMap>(std::move(details));
}

TransactionActivityModel::Row TransactionActivityModel::displayRow(const Row& source)
{
    Row row = source;
    bool limited{false};
    const auto clipped = [&limited](QVariantMap map) {
        bool text_limited{false};
        for (auto field = map.begin(); field != map.end(); ++field) if (field->metaType().id() == QMetaType::QString) {
            const auto text = field->toString();
            if (text.size() > 1024) {
                const QString clipped_text = text.left(1023) + QStringLiteral("…");
                *field = clipped_text; text_limited = true; limited = true;
            }
        }
        if (text_limited) map["textTruncated"] = true;
        return map;
    };
    const auto requests = [&](const QVariantList& values) {
        QVariantList visible;
        if (values.size() > 16) limited = true;
        for (int i = 0; i < std::min(16, int(values.size())); ++i) visible.append(clipped(values[i].toMap()));
        return visible;
    };
    for (const auto role : {AddressRole, LabelRole, SearchTextRole}) {
        const auto text = row.value(role).toString();
        if (text.size() > 1024) {
            const QString clipped_text = text.left(1023) + QStringLiteral("…");
            row[role] = clipped_text; limited = true;
        }
    }
    QVariantList actions;
    const auto full = source.value(ActionsRole).toList();
    if (full.size() > 64) limited = true;
    for (int i = 0; i < std::min(64, int(full.size())); ++i) {
        auto action = clipped(full[i].toMap());
        const auto inputs = action.value("inputs").toList();
        if (inputs.size() > 64) limited = true;
        action["inputCount"] = inputs.size(); action["inputs"] = inputs.mid(0, 64);
        const auto matches = action.value("paymentRequests").toList();
        action["paymentRequestCount"] = matches.size(); action["paymentRequests"] = requests(matches);
        actions.append(action);
    }
    row[ActionsRole] = actions;
    const auto matches = source.value(PaymentRequestsRole).toList();
    row[PaymentRequestCountRole] = matches.size();
    row[PaymentRequestsRole] = requests(matches);
    row[PreviewLimitedRole] = limited;
    return row;
}

QVariantMap TransactionActivityModel::buildDetails(const QString& txid, const Row& row,
    const Snapshot& snapshot, const std::shared_ptr<const walletrequests::Snapshot>& history, int unit, bool full)
{
    // The role names never change; build their strings once (thread-safe static).
    static const std::vector<std::pair<int, QString>> names = [] {
        std::vector<std::pair<int, QString>> result;
        const auto all = roles();
        for (auto it = all.cbegin(); it != all.cend(); ++it) result.emplace_back(it.key(), QString::fromUtf8(it.value()));
        return result;
    }();
    const auto visible = displayRow(row);
        QVariantMap result;
        for (const auto& [role, name] : names) result.insert(name, visible.value(role));
        const auto record_it = snapshot.records.constFind(txid);
        if (record_it == snapshot.records.cend()) return result;
        const auto& record = record_it.value();
        result.insert("blockHeight", record.status_known && record.depth > 0 ? QVariant{record.block_height} : QVariant{});
        if (!full) return result;
        if (snapshot.detail_txid != txid) return result;
        result.insert("detailsLoading", !snapshot.flow_resolved);
        result.insert("detailsError", snapshot.detail_missing ? tr("This transaction is no longer available.") : QString{});
        result.insert("canBump", snapshot.can_bump && !result.value("isInactive").toBool());
        if (snapshot.flow.isEmpty()) return result;
        QVariantMap flow = snapshot.flow;
        for (const QString& side : {QStringLiteral("inputs"), QStringLiteral("outputs")}) {
            QVariantList entries;
            for (const auto& value : flow.value(side).toList()) {
                QVariantMap entry = value.toMap();
                const QString address = entry.value("address").toString();
                const bool output = side == "outputs";
                const bool mine = entry.value("ownership") == "wallet";
                const auto requests = output && mine && entry.value("amountSat").toLongLong() > 0
                    ? RequestsForAddress(history, address) : QVariantList{};
                entry.insert("paymentRequests", requests);
                entry.insert("label", !requests.isEmpty() ? requests.first().toMap().value("noteSelf").toString()
                    : snapshot.detail_labels.value(address));
                entry.insert("amount", entry.value("amountKnown").toBool()
                    ? formatAmount(entry.value("amountSat").toLongLong(), false, unit) : QString{});
                entries.append(entry);
            }
            flow.insert(side, entries);
        }
        const bool fee_known = flow.value("feeKnown").toBool();
        const qint64 vsize = flow.value("virtualSize").toLongLong();
        flow.insert("feeAmount", fee_known ? formatAmount(flow.value("feeSat").toLongLong(), false, unit) : QString{});
        result.insert("flow", flow);
        result.insert("rawAvailable", snapshot.flow_resolved && !snapshot.raw_transaction.isEmpty());
        result.insert("virtualSize", vsize);
        result.insert("size", flow.value("size"));
        result.insert("weight", flow.value("weight"));
        result.insert("version", flow.value("version"));
        result.insert("lockTime", flow.value("lockTime"));
        result.insert("feeKnown", fee_known);
        result.insert("feeSat", flow.value("feeSat"));
        result.insert("feeRateSatPerVb", fee_known && vsize > 0
            ? QVariant{double(flow.value("feeSat").toLongLong()) / vsize} : QVariant{});
        result.insert("signalsRbf", flow.value("signalsRbf"));
        return result;
}


QString TransactionActivityModel::formatAmount(CAmount amount, bool receive, int display_unit)
{
    const auto unit = QmlBitcoinUnits::fromDisplayUnit(display_unit);
    if (amount == std::numeric_limits<CAmount>::min()) throw std::runtime_error("Activity amount is outside the supported range");
    return QmlBitcoinUnits::formatForDisplay(unit, qAbs(amount), receive) + QLatin1Char(' ')
        + QmlBitcoinUnits::label(unit, amount);
}
