// Copyright (c) 2025-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/coinslistmodel.h>
#include <qml/applocale.h>
#include <qml/bitcoinamount.h>
#include <qml/datelocale.h>
#include <qml/guithread.h>
#include <qml/localeformat.h>
#include <qml/models/walletmodel.h>
#include <qml/offguideleter.h>
#include <key_io.h>
#include <script/solver.h>
#include <QLocale>
#include <QPointer>
#include <algorithm>
#include <atomic>
#include <limits>
#include <map>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace {
constexpr size_t LOCK_BATCH_SIZE{32};
} // namespace

struct CoinsListModel::Coin {
    COutPoint outpoint;
    QString address, note, id, amount_text, group;
    CAmount amount{0};
    QDateTime date;
    bool locked{false}, first{false}, last{false};
    bool operator==(const Coin&) const = default;
};

struct CoinsListModel::Controls {
    QString search, sort, filter, group;
    qint64 min{-1}, max{-1};
    bool descending{true};
    QLocale names_locale{QmlUtil::GregorianLocale()};
    QLocale regional_locale{QmlUtil::GregorianLocale()};
};

struct CoinsListModel::Inventory {
    std::vector<Coin> coins;
    std::map<QString, size_t> by_id;
    std::map<COutPoint, CAmount> amounts;
    Selection outpoints;
    Selection spendable;
    int locked_count{0};
    qint64 total{0}, locked_total{0}, min{0}, max{0};
};

struct CoinsListModel::View {
    std::shared_ptr<const Inventory> inventory;
    std::vector<Coin> rows;
};

struct CoinsListModel::PendingLock {
    quint64 id{0};
    std::shared_ptr<const walletopening::Session::Action> action;
    QStringList ids;
    std::shared_ptr<const Selection> marks_at_start;
    bool locked{false}, from_marks{false};
    std::shared_ptr<LockResult> receipt;
};

// Executes one admitted coin-lock job on the wallet Core strand in <=32-coin
// turns so large batches do not starve reads and finish even if the GUI closes.
struct CoinsListModel::LockRunner : std::enable_shared_from_this<LockRunner> {
    std::shared_ptr<walletopening::Session> opening;
    std::shared_ptr<const walletopening::Session::Action> action;
    std::shared_ptr<LockResult> receipt;
    guithread::Post post_gui;
    QPointer<CoinsListModel> observer;
    quint64 id{0};
    std::vector<COutPoint> targets;
    std::vector<LockItemOutcome> items;
    size_t cursor{0}, requested{0}, changed{0};
    bool locked{false}, from_marks{false};
    bool failed{false}, uncertain{false}, already_locked{false};

    void startNextBatch()
    {
        if (failed || uncertain || cursor >= targets.size()) {
            finish();
            return;
        }
        const auto self = shared_from_this();
        const size_t begin = cursor;
        const size_t end = std::min(begin + LOCK_BATCH_SIZE, targets.size());
        const auto post_action = opening->actionPost(action);
        const bool submitted = post_action && post_action([self, begin, end] {
            try {
                self->opening->withWallet([&](interfaces::Wallet& wallet) {
                    for (size_t i = begin; i < end; ++i) {
                        auto& item = self->items[i];
                        try {
                            const auto& target = self->targets[i];
                            if (self->locked) {
                                bool available{false}, already_locked{false};
                                try {
                                    const auto current = wallet.getCoins({target});
                                    available = current.size() == 1 && !current.front().txout.IsNull() &&
                                        !current.front().is_spent && current.front().depth_in_main_chain >= 0;
                                    if (available) already_locked = wallet.isLockedCoin(target);
                                } catch (...) { available = false; /* No mutation was attempted. */ }
                                if (!available || already_locked) {
                                    // Public Wallet cannot report lock persistence.
                                    // Never silently upgrade a possibly temporary lock.
                                    item.state = already_locked ? LockItemOutcome::State::AlreadyLocked : LockItemOutcome::State::Failed;
                                    self->already_locked |= already_locked;
                                    self->failed = true;
                                    continue;
                                }
                            }
                            if (self->locked ? wallet.lockCoin(target, true) : wallet.unlockCoin(target)) {
                                item.state = LockItemOutcome::State::Changed;
                                ++self->changed;
                            } else {
                                item.state = LockItemOutcome::State::Failed;
                                self->failed = true;
                            }
                        } catch (...) {
                            item.state = LockItemOutcome::State::Unknown;
                            self->uncertain = true;
                        }
                        if (self->uncertain) break;
                    }
                    self->cursor = self->uncertain ? end : end;
                });
            } catch (...) {
                for (size_t i = begin; i < end; ++i) {
                    if (self->items[i].state == LockItemOutcome::State::NotAttempted) {
                        self->items[i].state = LockItemOutcome::State::Unknown;
                    }
                }
                self->cursor = end;
                self->uncertain = true;
            }
            if (self->uncertain || self->cursor >= self->targets.size()) {
                self->finish();
            } else {
                self->startNextBatch();
            }
        });
        if (!submitted) {
            failed = true;
            finish();
        }
    }

    void finish()
    {
        LockOutcome outcome{
            failed, uncertain, already_locked, locked, from_marks,
            requested, changed, std::move(items)};
        if (receipt) receipt->complete(outcome);
        auto post = std::move(post_gui);
        auto guard = observer;
        const auto job_id = id;
        action.reset();
        opening.reset();
        receipt.reset();
        targets.clear();
        if (post) {
            post([guard, job_id, outcome = std::move(outcome)]() mutable {
                if (guard) guard->finishLock(job_id, std::move(outcome));
            });
        }
    }
};

struct CoinsListModel::Disposed {
    std::vector<std::shared_ptr<const Coin>> rows;
    std::unique_ptr<coinselection::Session> session;
    std::shared_ptr<const Inventory> inventory;
    std::shared_ptr<const View> published;
    std::shared_ptr<LockResult> last_lock;
};

CoinsListModel::CoinsListModel(WalletModel* parent) : QAbstractListModel(parent), m_wallet_model(parent)
{
    m_filter_timer.setSingleShot(true);
    connect(&m_filter_timer, &QTimer::timeout, this, &CoinsListModel::launchViewProjection);
    if (parent) {
        connect(parent, &WalletModel::transactionChanged, this, &CoinsListModel::update);
        connect(parent, &WalletModel::addressListChanged, this, &CoinsListModel::update);
        connect(parent, &WalletModel::walletContentsChanged, this, &CoinsListModel::update);
    }
}

CoinsListModel::~CoinsListModel()
{
    close();
    cleanupValues();
}

bool CoinsListModel::loading() const
{
    return !m_stopping && (
        (m_inventory_task && m_inventory_task->busy()) ||
        (m_view_task && m_view_task->busy()) ||
        m_filter_timer.isActive() ||
        m_read_after_locks);
}

CoinsListModel::Controls CoinsListModel::currentControls() const
{
    return {m_search, m_sort, m_filter, m_group, m_min_amount, m_max_amount, m_descending,
            QmlUtil::GregorianLocale(QmlNamesLocale()), QmlUtil::GregorianLocale()};
}

void CoinsListModel::setOpening(std::shared_ptr<walletopening::Session> opening, guithread::Post post)
{
    if (m_stopping || !opening || (m_opening && m_opening != opening) || m_inventory_task) return;
    m_opening = std::move(opening);
    m_post = guithread::ReliablePost(post ? std::move(post) : guithread::QueuedPost());
    const QPointer<CoinsListModel> observer{this};
    const auto session = m_opening;
    try {
        auto disposed = walletopening::DeleteOffGui<Disposed>(session, [] { return std::make_unique<Disposed>(); });
        if (!disposed) throw std::runtime_error{"Coin cleanup could not be reserved"};
        auto selection_session = std::make_unique<coinselection::Session>([session](Selection values) {
            return walletopening::DeleteOffGui<Selection>(session, [values = std::move(values)]() mutable {
                return std::make_unique<Selection>(std::move(values));
            });
        });
        if (!selection_session->ready()) throw std::runtime_error{"Coin selection cleanup could not be reserved"};
        auto view_queue = session->ioQueue();
        if (!view_queue) view_queue = session->utilityQueue();
        if (!view_queue) throw std::runtime_error{"Coin view queue unavailable"};
        const auto on_busy = [observer] {
            if (observer && !observer->m_stopping) Q_EMIT observer->viewChanged();
        };
        m_stopped = std::move(disposed);
        m_session = std::move(selection_session);
        m_inventory_task = std::make_unique<execution::AsyncTask>(session->readPost(), on_busy, m_post);
        m_view_task = std::make_unique<execution::AsyncTask>(std::move(view_queue), on_busy, m_post);
        requestInventoryRead();
        if (observer && !m_stopping && !m_inventory_task->busy()) {
            throw std::runtime_error{"Coin refresh could not be scheduled"};
        }
    } catch (...) {
        if (!observer || m_stopping) return;
        m_inventory_task.reset();
        m_view_task.reset();
        m_session.reset();
        m_stopped.reset();
        setReadError(tr("Wallet coin services could not be initialized."));
    }
}

void CoinsListModel::close()
{
    if (m_stopping) return;
    m_stopping = true;
    m_filter_timer.stop();
    m_read_after_locks = false;
    if (m_inventory_task) m_inventory_task->close();
    if (m_view_task) m_view_task->close();
    m_lock_queue.clear();
    m_lock_active = false;
    if (!m_changing_rows) cleanupValues();
}

void CoinsListModel::cleanupValues()
{
    if (auto disposed = std::move(m_stopped)) {
        disposed->rows = std::move(m_rows);
        disposed->session = std::move(m_session);
        disposed->inventory = std::move(m_inventory);
        disposed->published = std::move(m_published_view);
        disposed->last_lock = std::move(m_last_lock);
    } else {
        m_rows.clear();
        m_session.reset();
        m_inventory.reset();
        m_published_view.reset();
        m_last_lock.reset();
    }
}

void CoinsListModel::setReadError(const QString& error)
{
    if (m_read_error == error) return;
    m_read_error = error;
    Q_EMIT readErrorChanged();
}

int CoinsListModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_rows.size());
}

QVariant CoinsListModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.model() != this || index.column() != 0 || index.row() < 0 || index.row() >= rowCount()) return {};
    const auto& coin = *m_rows[static_cast<size_t>(index.row())];
    switch (role) {
    case AddressRole: return coin.address;
    case AmountRole: return coin.amount_text;
    case AmountSatoshiRole: return static_cast<qint64>(coin.amount);
    case DateTimeRole: return coin.date;
    case LabelRole: return coin.note;
    case LockedRole: return coin.locked;
    case SelectedRole: return m_session && m_session->selection() && m_session->selection()->contains(coin.outpoint);
    case CoinIdRole: return coin.id;
    case GroupRole: return coin.group;
    case GroupFirstRole: return coin.first;
    case GroupLastRole: return coin.last;
    case MarkedRole: return m_session && m_session->marks() && m_session->marks()->contains(coin.outpoint);
    default: return {};
    }
}

QHash<int, QByteArray> CoinsListModel::roleNames() const
{
    return {{AddressRole, "address"}, {AmountRole, "amount"}, {DateTimeRole, "date"}, {LabelRole, "label"},
            {LockedRole, "locked"}, {SelectedRole, "selected"}, {AmountSatoshiRole, "amountSatoshi"}, {CoinIdRole, "coinId"},
            {GroupRole, "groupTitle"}, {GroupFirstRole, "groupFirst"}, {GroupLastRole, "groupLast"}, {MarkedRole, "walletMarked"}};
}

void CoinsListModel::update()
{
    if (m_stopping || !m_inventory_task || !m_opening || !m_opening->available()) return;
    requestInventoryRead();
}

void CoinsListModel::requestInventoryRead()
{
    if (m_stopping || !m_inventory_task || !m_opening) return;
    if (m_lock_active || !m_lock_queue.empty()) {
        m_read_after_locks = true;
        Q_EMIT viewChanged();
        return;
    }
    const auto session = m_opening;
    if (!m_inventory_task->replace(
            [session](const std::atomic_bool& cancelled) -> std::shared_ptr<const Inventory> {
                if (cancelled.load(std::memory_order_acquire)) {
                    throw execution::NotStarted{execution::NotStarted::Cause::Cancelled};
                }
                auto value = session->readOnStrand([&](interfaces::Wallet& wallet) {
                    auto snapshot = walletopening::DeleteOffGui<Inventory>(session, [&] {
                        auto result = std::make_unique<Inventory>();
                        bool first{true};
                        for (const auto& [ancestor, outputs] : wallet.listCoins()) {
                            for (const auto& [outpoint, output] : outputs) {
                                if (output.is_spent) continue;
                                CTxDestination destination;
                                if (!ExtractDestination(output.txout.scriptPubKey, destination)) destination = ancestor;
                                std::string label;
                                wallet.getAddress(destination, &label, nullptr);
                                Coin coin;
                                coin.outpoint = outpoint;
                                coin.id = QString::fromStdString(outpoint.hash.GetHex()) + ":" + QString::number(outpoint.n);
                                coin.address = QString::fromStdString(EncodeDestination(destination));
                                coin.note = QString::fromStdString(label);
                                coin.amount = output.txout.nValue;
                                coin.amount_text = BitcoinAmount::satsToBtcString(coin.amount);
                                coin.date = QDateTime::fromSecsSinceEpoch(output.time);
                                coin.locked = wallet.isLockedCoin(outpoint);
                                result->total += coin.amount;
                                if (coin.locked) {
                                    ++result->locked_count;
                                    result->locked_total += coin.amount;
                                } else {
                                    result->spendable.insert(outpoint);
                                }
                                if (first) {
                                    result->min = result->max = coin.amount;
                                    first = false;
                                } else {
                                    result->min = std::min(result->min, qint64{coin.amount});
                                    result->max = std::max(result->max, qint64{coin.amount});
                                }
                                result->by_id.emplace(coin.id, result->coins.size());
                                result->amounts.emplace(outpoint, coin.amount);
                                result->outpoints.insert(outpoint);
                                result->coins.push_back(std::move(coin));
                            }
                        }
                        return result;
                    });
                    if (!snapshot) throw std::runtime_error{"Coin snapshot cleanup could not be reserved"};
                    return std::shared_ptr<const Inventory>{std::move(snapshot)};
                });
                if (!value) throw execution::NotStarted{execution::NotStarted::Cause::Cancelled};
                return std::move(*value);
            },
            [this](std::shared_ptr<const Inventory> snapshot) {
                if (m_stopping) return;
                if (m_lock_active || !m_lock_queue.empty()) {
                    // Discard pre-lock inventory; a fresh read runs after pending locks finish.
                    m_read_after_locks = true;
                    return;
                }
                const QPointer<CoinsListModel> guard{this};
                setReadError({});
                if (!guard || m_stopping) return;
                m_inventory = std::move(snapshot);
                launchViewProjection();
            },
            [this](std::exception_ptr) {
                if (m_stopping) return;
                if (m_lock_active || !m_lock_queue.empty()) {
                    m_read_after_locks = true;
                    return;
                }
                const QPointer<CoinsListModel> guard{this};
                setReadError(tr("Wallet coins could not be refreshed."));
                if (guard && !m_stopping) Q_EMIT viewChanged();
            })) {
        setReadError(tr("Wallet coins could not be refreshed."));
    }
}

void CoinsListModel::startViewProjection(bool immediate)
{
    if (m_stopping || !m_view_task || !m_opening) return;
    if (!immediate && m_filter_debounce_ms > 0) {
        m_filter_timer.start(m_filter_debounce_ms);
        Q_EMIT viewChanged();
        return;
    }
    m_filter_timer.stop();
    launchViewProjection();
}

void CoinsListModel::launchViewProjection()
{
    if (m_stopping || !m_view_task || !m_opening) return;
    if (!m_inventory) {
        Q_EMIT viewChanged();
        return;
    }
    const auto session = m_opening;
    const auto inventory = m_inventory;
    auto controls = currentControls();
    if (!m_view_task->replace(
            [session, inventory, controls = std::move(controls)](const std::atomic_bool& cancelled) -> std::shared_ptr<const View> {
                if (inventory->coins.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
                    throw std::runtime_error{"Coin inventory exceeds Qt model index range"};
                }
                auto result = walletopening::DeleteOffGui<View>(session, [&] {
                    auto view = std::make_unique<View>();
                    view->inventory = inventory;
                    view->rows.reserve(inventory->coins.size());
                    for (const auto& coin : inventory->coins) {
                        if (cancelled.load(std::memory_order_relaxed)) {
                            throw execution::NotStarted{execution::NotStarted::Cause::Cancelled};
                        }
                        if (!controls.search.isEmpty() &&
                            !coin.note.contains(controls.search, Qt::CaseInsensitive) &&
                            !coin.address.contains(controls.search, Qt::CaseInsensitive) &&
                            !coin.id.contains(controls.search, Qt::CaseInsensitive)) continue;
                        if ((controls.filter == "locked" && !coin.locked) ||
                            (controls.filter == "spendable" && coin.locked)) continue;
                        if ((controls.min >= 0 && coin.amount < controls.min) ||
                            (controls.max >= 0 && coin.amount > controls.max)) continue;
                        auto row = coin;
                        const QLocale& names = controls.names_locale;
                        const QLocale& regional = controls.regional_locale;
                        row.group = controls.group == "address" ? coin.address
                            : LocaleFormat::latinDigits(names.toString(
                                coin.date.date(),
                                QmlWordDateFormat(controls.group == "month" ? QmlWordDate::MonthYear : QmlWordDate::Long, names, regional)), names);
                        view->rows.push_back(std::move(row));
                    }
                    if (cancelled.load(std::memory_order_relaxed)) {
                        throw execution::NotStarted{execution::NotStarted::Cause::Cancelled};
                    }
                    std::sort(view->rows.begin(), view->rows.end(), [&](const Coin& x, const Coin& y) {
                        if (controls.group == "address" && x.address != y.address) return x.address < y.address;
                        if (controls.group == "month" || controls.group == "date") {
                            const auto format = controls.group == "month" ? "yyyyMM" : "yyyyMMdd";
                            const auto xm = x.date.toString(format), ym = y.date.toString(format);
                            if (xm != ym) return controls.descending ? xm > ym : xm < ym;
                        }
                        int cmp{0};
                        if (controls.sort == "amount") cmp = x.amount < y.amount ? -1 : x.amount > y.amount ? 1 : 0;
                        else if (controls.sort == "label") cmp = QString::localeAwareCompare(x.note.toCaseFolded(), y.note.toCaseFolded());
                        else cmp = x.date < y.date ? -1 : x.date > y.date ? 1 : 0;
                        return cmp == 0 ? x.outpoint < y.outpoint : controls.descending ? cmp > 0 : cmp < 0;
                    });
                    for (size_t row{0}; row < view->rows.size(); ++row) {
                        auto& value = view->rows[row];
                        value.first = row == 0 || view->rows[row - 1].group != value.group;
                        value.last = row + 1 == view->rows.size() || view->rows[row + 1].group != value.group;
                    }
                    return view;
                });
                if (!result) throw std::runtime_error{"Coin view cleanup could not be reserved"};
                return std::shared_ptr<const View>{std::move(result)};
            },
            [this](std::shared_ptr<const View> view) {
                if (!m_stopping) applyView(std::move(view));
            },
            [this](std::exception_ptr) {
                if (m_stopping) return;
                const QPointer<CoinsListModel> guard{this};
                setReadError(tr("Wallet coins could not be refreshed."));
                if (guard && !m_stopping) Q_EMIT viewChanged();
            })) {
        setReadError(tr("Wallet coins could not be refreshed."));
    }
}

void CoinsListModel::applyView(std::shared_ptr<const View> target)
{
    if (m_stopping || m_changing_rows || !target) return;
    const QPointer<CoinsListModel> guard{this};
    setReadError({});
    if (!guard || m_stopping) return;

    const int target_count = static_cast<int>(target->rows.size());
    if (m_rows.empty() && target_count > 0) {
        // Initial / empty-to-populated load: single batched contiguous insert.
        m_changing_rows = true;
        beginInsertRows({}, 0, target_count - 1);
        if (!guard) return;
        m_rows.reserve(target->rows.size());
        for (size_t i = 0; i < target->rows.size(); ++i) {
            m_rows.emplace_back(target, &target->rows[i]);
        }
        endInsertRows();
        if (!guard) return;
        m_changing_rows = false;
        if (m_stopping) { cleanupValues(); return; }
    } else if (target_count == 0 && !m_rows.empty()) {
        // Populated-to-empty filter: single batched contiguous remove.
        m_changing_rows = true;
        beginRemoveRows({}, 0, static_cast<int>(m_rows.size()) - 1);
        if (!guard) return;
        m_rows.clear();
        endRemoveRows();
        if (!guard) return;
        m_changing_rows = false;
        if (m_stopping) { cleanupValues(); return; }
    } else if (target_count > 0) {
        // Single-turn in-place diff (#1119): never emits beginResetModel(),
        // preserves QPersistentModelIndex across live refreshes and reorders,
        // and batches contiguous inserts/trailing removals.
        std::unordered_map<QString, int> positions;
        positions.reserve(m_rows.size());
        for (int i = 0; i < static_cast<int>(m_rows.size()); ++i) {
            positions.emplace(m_rows[static_cast<size_t>(i)]->id, i);
        }
        int row = 0;
        while (row < target_count) {
            if (!positions.contains(target->rows[static_cast<size_t>(row)].id)) {
                int end = row + 1;
                while (end < target_count && !positions.contains(target->rows[static_cast<size_t>(end)].id)) {
                    ++end;
                }
                const int count_added = end - row;
                m_changing_rows = true;
                beginInsertRows({}, row, end - 1);
                if (!guard) return;
                std::vector<std::shared_ptr<const Coin>> inserted;
                inserted.reserve(static_cast<size_t>(count_added));
                for (int i = row; i < end; ++i) {
                    inserted.emplace_back(target, &target->rows[static_cast<size_t>(i)]);
                }
                m_rows.insert(m_rows.begin() + row,
                              std::make_move_iterator(inserted.begin()),
                              std::make_move_iterator(inserted.end()));
                for (auto& [k, pos] : positions) {
                    if (pos >= row) pos += count_added;
                }
                for (int i = row; i < end; ++i) {
                    positions.emplace(m_rows[static_cast<size_t>(i)]->id, i);
                }
                endInsertRows();
                if (!guard) return;
                m_changing_rows = false;
                if (m_stopping) { cleanupValues(); return; }
                row = end;
                continue;
            }
            const auto value = std::shared_ptr<const Coin>{target, &target->rows[static_cast<size_t>(row)]};
            const int from = positions.at(value->id);
            if (from != row) {
                m_changing_rows = true;
                beginMoveRows({}, from, from, {}, from < row ? row + 1 : row);
                if (!guard) return;
                auto moved = std::move(m_rows[static_cast<size_t>(from)]);
                if (from < row) {
                    for (int i = from; i < row; ++i) {
                        m_rows[static_cast<size_t>(i)] = std::move(m_rows[static_cast<size_t>(i + 1)]);
                        positions[m_rows[static_cast<size_t>(i)]->id] = i;
                    }
                } else {
                    for (int i = from; i > row; --i) {
                        m_rows[static_cast<size_t>(i)] = std::move(m_rows[static_cast<size_t>(i - 1)]);
                        positions[m_rows[static_cast<size_t>(i)]->id] = i;
                    }
                }
                m_rows[static_cast<size_t>(row)] = std::move(moved);
                positions[value->id] = row;
                endMoveRows();
                if (!guard) return;
                m_changing_rows = false;
                if (m_stopping) { cleanupValues(); return; }
            }
            auto& slot = m_rows[static_cast<size_t>(row)];
            const bool changed = *slot != *value;
            slot = value;
            if (changed) {
                Q_EMIT dataChanged(index(row), index(row));
                if (!guard || m_stopping) return;
            }
            ++row;
        }
        if (static_cast<int>(m_rows.size()) > target_count) {
            m_changing_rows = true;
            beginRemoveRows({}, target_count, static_cast<int>(m_rows.size()) - 1);
            if (!guard) return;
            m_rows.resize(static_cast<size_t>(target_count));
            endRemoveRows();
            if (!guard) return;
            m_changing_rows = false;
            if (m_stopping) { cleanupValues(); return; }
        }
    }

    const auto prev_missing = missingSelectedCoins();
    const auto prev_marked = markedCount();
    m_inventory = target->inventory;
    if (m_session && m_inventory) {
        m_session->recheckWalletList(m_inventory->spendable);
        m_session->retainMarks(m_inventory->outpoints);
    }
    const bool marks_changed = markedCount() != prev_marked;
    const bool selection_changed = missingSelectedCoins() != prev_missing;
    m_coin_count = m_inventory ? static_cast<int>(m_inventory->coins.size()) : 0;
    m_locked_count = m_inventory ? m_inventory->locked_count : 0;
    m_total = m_inventory ? m_inventory->total : 0;
    m_locked_total = m_inventory ? m_inventory->locked_total : 0;
    m_available_min = m_inventory ? m_inventory->min : 0;
    m_available_max = m_inventory ? m_inventory->max : 0;
    refreshSelectedTotal();
    m_published_view = std::move(target);
    if (marks_changed) { Q_EMIT marksChanged(); if (!guard || m_stopping) return; }
    Q_EMIT coinCountChanged(); if (!guard || m_stopping) return;
    Q_EMIT selectedCoinsCountChanged(); if (!guard || m_stopping) return;
    if (selection_changed) { Q_EMIT selectionSnapshotChanged(); if (!guard || m_stopping) return; }
    Q_EMIT viewChanged();
}

void CoinsListModel::setSearchText(const QString& v) { if (m_search != v) { m_search = v; startViewProjection(/*immediate=*/false); } }
void CoinsListModel::setSortBy(const QString& v) { if ((v == "date" || v == "amount" || v == "label") && m_sort != v) { m_sort = v; startViewProjection(/*immediate=*/true); } }
void CoinsListModel::setSortDescending(bool v) { if (m_descending != v) { m_descending = v; startViewProjection(/*immediate=*/true); } }
void CoinsListModel::setFilter(const QString& v) { if ((v == "all" || v == "spendable" || v == "locked") && m_filter != v) { m_filter = v; startViewProjection(/*immediate=*/true); } }
void CoinsListModel::setGroupBy(const QString& v) { if ((v == "date" || v == "month" || v == "address") && m_group != v) { m_group = v; startViewProjection(/*immediate=*/true); } }
void CoinsListModel::setMinAmount(qint64 v) { v = v < 0 ? -1 : v; if (m_min_amount != v) { m_min_amount = v; startViewProjection(/*immediate=*/false); } }
void CoinsListModel::setMaxAmount(qint64 v) { v = v < 0 ? -1 : v; if (m_max_amount != v) { m_max_amount = v; startViewProjection(/*immediate=*/false); } }

void CoinsListModel::refreshSelectedTotal()
{
    qint64 total{0};
    if (m_session && m_session->selection() && m_inventory) {
        for (const auto& outpoint : *m_session->selection()) {
            if (const auto it = m_inventory->amounts.find(outpoint); it != m_inventory->amounts.end()) {
                total += it->second;
            }
        }
    }
    m_selected_total = total;
}

void CoinsListModel::emitRoleChangesForDiff(const Selection& before, const Selection& after, int role)
{
    if (m_rows.empty()) return;
    std::set<COutPoint> changed;
    std::set_symmetric_difference(before.begin(), before.end(), after.begin(), after.end(),
                                  std::inserter(changed, changed.begin()));
    if (changed.empty()) return;
    int first = -1, last = -1;
    for (int row = 0; row < static_cast<int>(m_rows.size()); ++row) {
        if (changed.contains(m_rows[static_cast<size_t>(row)]->outpoint)) {
            if (first < 0) first = row;
            last = row;
        }
    }
    if (first >= 0) Q_EMIT dataChanged(index(first), index(last), {role});
}

bool CoinsListModel::applySelectionAction(coinselection::Session::Action intent,
                                          std::optional<COutPoint> outpoint,
                                          std::shared_ptr<const Selection> replacement)
{
    if (m_stopping || !m_session || !m_opening || !m_opening->available()) return false;
    const auto before = m_session->selection();
    const auto prev_missing = missingSelectedCoins();
    const auto transition = m_session->apply(intent, outpoint, std::move(replacement));
    if (transition.failed) {
        setReadError(tr("The coin selection could not be updated."));
        return false;
    }
    if (transition.changed || missingSelectedCoins() != prev_missing) {
        refreshSelectedTotal();
        const QPointer<CoinsListModel> guard{this};
        if (before && m_session->selection()) {
            emitRoleChangesForDiff(*before, *m_session->selection(), SelectedRole);
            if (!guard || m_stopping) return true;
        }
        Q_EMIT selectedCoinsCountChanged();
        if (!guard || m_stopping) return true;
        Q_EMIT selectionSnapshotChanged();
    }
    return true;
}

quint64 CoinsListModel::requestSelectionDelta(const COutPoint& outpoint, bool selected)
{
    if (!applySelectionAction(selected ? coinselection::Session::Action::Select
                                       : coinselection::Session::Action::Unselect, outpoint)) return 0;
    return ++m_selection_handle;
}

quint64 CoinsListModel::requestReplaceSelection(std::shared_ptr<const Selection> replacement)
{
    if (!applySelectionAction(coinselection::Session::Action::Replace, {}, std::move(replacement))) return 0;
    return ++m_selection_handle;
}

void CoinsListModel::toggleCoinSelection(int row)
{
    if (m_stopping || row < 0 || row >= rowCount()) return;
    applySelectionAction(coinselection::Session::Action::Toggle, m_rows[static_cast<size_t>(row)]->outpoint);
}

bool CoinsListModel::toggleCoinSelectionById(const QString& id)
{
    if (m_stopping) return false;
    bool selected{false};
    if (m_published_view && m_published_view->inventory) {
        const auto& inv = *m_published_view->inventory;
        const auto found = inv.by_id.find(id);
        selected = found != inv.by_id.end() &&
            applySelectionAction(coinselection::Session::Action::Toggle, inv.coins[found->second].outpoint);
    }
    QString error = selected ? QString{} : tr("This coin is no longer available. Try again.");
    if (std::exchange(m_selection_error, std::move(error)) != m_selection_error) Q_EMIT selectionSnapshotChanged();
    return selected;
}

bool CoinsListModel::refuseMark(bool clearing)
{
    m_mark_error = clearing ? tr("Coin marks could not be cleared. Try again.") : tr("This coin could not be marked. Try again.");
    Q_EMIT marksChanged();
    return false;
}

bool CoinsListModel::applyMark(std::optional<COutPoint> outpoint)
{
    if (m_stopping) return false;
    if (!m_session || !m_opening || !m_opening->available()) return refuseMark(!outpoint);
    const auto before = m_session->marks();
    const auto change = m_session->toggleMark(outpoint);
    if (change.failed) return refuseMark(!outpoint);
    m_mark_error.clear();
    const QPointer<CoinsListModel> guard{this};
    if (before && m_session->marks()) {
        emitRoleChangesForDiff(*before, *m_session->marks(), MarkedRole);
        if (!guard || m_stopping) return true;
    }
    Q_EMIT marksChanged();
    return true;
}

bool CoinsListModel::toggleMarkById(const QString& id)
{
    if (m_stopping) return false;
    if (!m_published_view || !m_published_view->inventory) return refuseMark(false);
    const auto& inv = *m_published_view->inventory;
    const auto found = inv.by_id.find(id);
    if (found == inv.by_id.end()) return refuseMark(false);
    return applyMark(inv.coins[found->second].outpoint);
}

bool CoinsListModel::clearMarks() { return applyMark({}); }
void CoinsListModel::beginSelection() { applySelectionAction(coinselection::Session::Action::Begin); }
void CoinsListModel::applySelection() { applySelectionAction(coinselection::Session::Action::Apply); }
void CoinsListModel::cancelSelection() { applySelectionAction(coinselection::Session::Action::Cancel); }

bool CoinsListModel::setManualInputSelection(const bool manual)
{
    if (m_stopping || !m_session || !m_opening || !m_opening->available()) return false;
    if (!selectionPending() && manual == manualInputSelection() &&
        (manual || !m_session->selection() || m_session->selection()->empty())) return true;
    return applySelectionAction(manual ? coinselection::Session::Action::ChooseManual
                                       : coinselection::Session::Action::ChooseAutomatic);
}

bool CoinsListModel::setCoinsLocked(const QStringList& ids, bool locked) { return lockCoins(ids, locked, false); }
bool CoinsListModel::lockMarkedCoins(bool locked) { return lockCoins({}, locked, true); }

bool CoinsListModel::lockCoins(const QStringList& ids, bool locked, bool marked)
{
    if (m_stopping) return false;
    const auto refuse = [&] {
        m_lock_error = marked || ids.size() != 1 ? tr("Some coins could not be updated. Try again.") : tr("This coin could not be updated. Try again.");
        Q_EMIT lockOperationChanged();
        return false;
    };
    if (!m_inventory_task || !m_session || !m_opening || !m_opening->available() || (!marked && ids.empty()) || m_lock_queue.size() >= 16) {
        return refuse();
    }
    const auto action = m_opening->startAction();
    if (!action) return refuse();
    const auto marks_at_start = marked ? m_session->marks() : std::shared_ptr<const Selection>{};
    auto receipt = std::make_shared<LockResult>();
    if (m_lock_queue.empty()) m_lock_error.clear();
    m_last_lock = receipt;
    m_lock_queue.push_back(PendingLock{++m_next_lock_id, action, ids, marks_at_start, locked, marked, std::move(receipt)});

    const QPointer<CoinsListModel> guard{this};
    if (marked && marks_at_start && !marks_at_start->empty()) {
        const auto before_marks = m_session->marks();
        m_session->toggleMark();
        if (before_marks && m_session->marks()) {
            emitRoleChangesForDiff(*before_marks, *m_session->marks(), MarkedRole);
            if (!guard || m_stopping) return true;
        }
        Q_EMIT marksChanged();
        if (!guard || m_stopping) return true;
    }
    if (!m_lock_active) startNextLock();
    if (!guard || m_stopping) return true;
    Q_EMIT lockOperationChanged();
    if (guard && !m_stopping) Q_EMIT selectionSnapshotChanged();
    return true;
}

void CoinsListModel::startNextLock()
{
    if (m_stopping || m_lock_active || m_lock_queue.empty() || !m_opening) return;
    m_lock_active = true;
    const auto& pending = m_lock_queue.front();
    auto runner = std::make_shared<LockRunner>();
    runner->opening = m_opening;
    runner->action = pending.action;
    runner->receipt = pending.receipt;
    runner->post_gui = m_post;
    runner->observer = this;
    runner->id = pending.id;
    runner->locked = pending.locked;
    runner->from_marks = pending.from_marks;

    if (pending.from_marks) {
        runner->requested = pending.marks_at_start ? pending.marks_at_start->size() : 0;
        if (!pending.marks_at_start || pending.marks_at_start->empty()) {
            runner->failed = true;
        } else {
            for (const auto& target : *pending.marks_at_start) {
                const QString id = QString::fromStdString(target.hash.GetHex()) + ":" + QString::number(target.n);
                runner->items.push_back({id, target, LockItemOutcome::State::NotAttempted});
                if (!m_inventory || !m_inventory->outpoints.contains(target)) {
                    runner->items.back().state = LockItemOutcome::State::Failed;
                    runner->failed = true;
                    continue;
                }
                runner->targets.push_back(target);
            }
            if (runner->failed) runner->targets.clear();
        }
    } else {
        const std::set<QString> requested{pending.ids.begin(), pending.ids.end()};
        runner->requested = requested.size();
        if (requested.empty()) {
            runner->failed = true;
        } else if (!m_inventory) {
            for (const auto& id : requested) runner->items.push_back({id, {}, LockItemOutcome::State::Failed});
            runner->failed = true;
        } else {
            for (const auto& id : requested) {
                const auto found = m_inventory->by_id.find(id);
                if (found == m_inventory->by_id.end()) {
                    runner->items.push_back({id, {}, LockItemOutcome::State::Failed});
                    runner->failed = true;
                    continue;
                }
                const auto target = m_inventory->coins[found->second].outpoint;
                runner->items.push_back({id, target, LockItemOutcome::State::NotAttempted});
                runner->targets.push_back(target);
            }
            if (runner->failed) runner->targets.clear();
        }
    }
    runner->startNextBatch();
}

void CoinsListModel::finishLock(quint64 id, LockOutcome outcome)
{
    if (m_stopping || m_lock_queue.empty() || m_lock_queue.front().id != id) return;
    m_lock_queue.pop_front();
    m_lock_active = false;
    const QPointer<CoinsListModel> guard{this};
    bool uncertain = outcome.uncertain;
    bool selection_changed{false}, marks_changed{false};
    if (m_session) {
        Selection locked_successes, restore;
        for (const auto& item : outcome.items) {
            if (outcome.locked && item.state == LockItemOutcome::State::Changed) {
                locked_successes.insert(item.outpoint);
            }
            if (outcome.from_marks && item.state != LockItemOutcome::State::Changed && !item.coin_id.isEmpty()) {
                restore.insert(item.outpoint);
            }
        }
        const auto before_sel = m_session->selection();
        const auto before_marks = m_session->marks();
        const auto prev_sel_rev = m_session->revision();
        const auto prev_marks_rev = m_session->marksRevision();
        if (!m_session->applyLockResults(locked_successes, restore)) uncertain = true;
        if (m_session->revision() != prev_sel_rev) {
            selection_changed = true;
            refreshSelectedTotal();
            if (before_sel && m_session->selection()) {
                emitRoleChangesForDiff(*before_sel, *m_session->selection(), SelectedRole);
                if (!guard || m_stopping) return;
            }
        }
        if (m_session->marksRevision() != prev_marks_rev) {
            marks_changed = true;
            if (before_marks && m_session->marks()) {
                emitRoleChangesForDiff(*before_marks, *m_session->marks(), MarkedRole);
                if (!guard || m_stopping) return;
            }
        }
    }
    if (uncertain) m_lock_error = tr("The coin may not have been locked or unlocked. Refresh before trying again.");
    else if (outcome.already_locked) m_lock_error = tr("Some coins were already locked. Unlock them before requesting a persistent lock.");
    else if (outcome.failed) m_lock_error = tr("Some coin lock changes could not be saved. Refresh before retrying.");

    if (!m_lock_queue.empty()) {
        startNextLock();
    } else {
        m_read_after_locks = false;
        requestInventoryRead();
        if (!guard || m_stopping) return;
        if (m_wallet_model) m_wallet_model->scheduleFeeEstimates();
    }
    if (!guard || m_stopping) return;
    Q_EMIT lockOperationChanged();
    if (!guard || m_stopping) return;
    if (marks_changed) { Q_EMIT marksChanged(); if (!guard || m_stopping) return; }
    if (selection_changed) { Q_EMIT selectedCoinsCountChanged(); if (!guard || m_stopping) return; }
    Q_EMIT selectionSnapshotChanged();
}
