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
#include <array>
#include <atomic>
#include <limits>
#include <map>
#include <stdexcept>
#include <utility>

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
    quint64 seq{0};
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
    quint64 read_seq{0}, controls_seq{0};
};

struct CoinsListModel::ViewDelivery {
    std::shared_ptr<const View> view;
    quint64 read_seq{0}, controls_seq{0};
    bool failed{false};
};

// Order-statistic AVL tree. Single-row edits never shift a wallet-sized GUI
// vector. Node identity survives rotations/moves; Qt owns persistent indexes.
struct CoinsListModel::Rows {
    struct Node {
        std::shared_ptr<const Coin> value;
        std::unique_ptr<Node> left, right;
        Node* parent{nullptr};
        int height{1}, count{1};
    };
    std::unique_ptr<Node> root;
    std::map<QString, Node*> by_id;
    static int size(const std::unique_ptr<Node>& n) { return n ? n->count : 0; }
    static int height(const std::unique_ptr<Node>& n) { return n ? n->height : 0; }
    static void update(Node* n) {
        n->height = 1 + std::max(height(n->left), height(n->right));
        n->count = 1 + size(n->left) + size(n->right);
        if (n->left) n->left->parent = n;
        if (n->right) n->right->parent = n;
    }
    static void rotateLeft(std::unique_ptr<Node>& node) {
        auto parent = node->parent;
        auto pivot = std::move(node->right);
        node->right = std::move(pivot->left);
        update(node.get());
        pivot->left = std::move(node);
        update(pivot.get());
        pivot->parent = parent;
        node = std::move(pivot);
    }
    static void rotateRight(std::unique_ptr<Node>& node) {
        auto parent = node->parent;
        auto pivot = std::move(node->left);
        node->left = std::move(pivot->right);
        update(node.get());
        pivot->right = std::move(node);
        update(pivot.get());
        pivot->parent = parent;
        node = std::move(pivot);
    }
    static void balance(std::unique_ptr<Node>& n) {
        if (!n) return;
        update(n.get());
        if (height(n->left) - height(n->right) > 1) {
            if (height(n->left->right) > height(n->left->left)) rotateLeft(n->left);
            rotateRight(n);
        } else if (height(n->right) - height(n->left) > 1) {
            if (height(n->right->left) > height(n->right->right)) rotateRight(n->right);
            rotateLeft(n);
        }
    }
    // A Qt row count fits int; an AVL tree of that size has height below 64.
    // Explicit ancestor paths avoid recursive GUI stack growth during edits.
    static void insert(std::unique_ptr<Node>& tree, int row, std::unique_ptr<Node> node) {
        std::array<std::unique_ptr<Node>*, 64> path{};
        size_t depth{0};
        auto* link = &tree;
        while (*link) {
            Q_ASSERT(depth < path.size());
            path[depth++] = link;
            const int before = size((*link)->left);
            if (row <= before) link = &(*link)->left;
            else { row -= before + 1; link = &(*link)->right; }
        }
        *link = std::move(node);
        while (depth) balance(*path[--depth]);
    }
    static std::unique_ptr<Node> take(std::unique_ptr<Node>& tree, int row) {
        std::array<std::unique_ptr<Node>*, 64> path{};
        size_t depth{0};
        auto* link = &tree;
        while (row != size((*link)->left)) {
            Q_ASSERT(depth < path.size());
            path[depth++] = link;
            const int before = size((*link)->left);
            if (row < before) link = &(*link)->left;
            else { row -= before + 1; link = &(*link)->right; }
        }
        auto removed = std::move(*link);
        auto* parent = removed->parent;
        if (!removed->right) *link = std::move(removed->left);
        else {
            std::array<std::unique_ptr<Node>*, 64> successors{};
            size_t count{0};
            auto* successor_link = &removed->right;
            while ((*successor_link)->left) {
                Q_ASSERT(count < successors.size());
                successors[count++] = successor_link;
                successor_link = &(*successor_link)->left;
            }
            auto successor = std::move(*successor_link);
            *successor_link = std::move(successor->right);
            while (count) balance(*successors[--count]);
            successor->left = std::move(removed->left);
            successor->right = std::move(removed->right);
            *link = std::move(successor);
        }
        if (*link) (*link)->parent = parent;
        balance(*link);
        removed->left.reset();
        removed->right.reset();
        removed->parent = nullptr;
        removed->height = removed->count = 1;
        while (depth) balance(*path[--depth]);
        return removed;
    }
    int count() const { return size(root); }
    Node* at(int row) const {
        auto* node = root.get();
        while (node) {
            const int before = size(node->left);
            if (row == before) return node;
            if (row < before) node = node->left.get();
            else { row -= before + 1; node = node->right.get(); }
        }
        return nullptr;
    }
    int rank(Node* node) const {
        int row = size(node->left);
        while (node->parent) {
            if (node == node->parent->right.get()) row += size(node->parent->left) + 1;
            node = node->parent;
        }
        return row;
    }
    void add(int row, std::shared_ptr<const Coin> value) {
        auto node = std::make_unique<Node>();
        node->value = std::move(value);
        by_id.emplace(node->value->id, node.get());
        insert(root, row, std::move(node));
        root->parent = nullptr;
    }
    void erase(int row) {
        auto node = take(root, row);
        by_id.erase(node->value->id);
        if (root) root->parent = nullptr;
    }
    void move(int from, int to) {
        auto node = take(root, from);
        insert(root, to, std::move(node));
        root->parent = nullptr;
    }
};

// Single serialized wallet + view pipeline. All Backend state is owned by the
// Session's Utility strand; wallet reads and lock chunks execute single-flight
// on the Session's Core strand so lock mutations and listCoins reads never race.
struct CoinsListModel::Backend : std::enable_shared_from_this<Backend> {
    struct Chunk {
        std::vector<LockItemOutcome> items;
        size_t changed{0};
        bool failed{false}, uncertain{false}, already_locked{false};
    };
    struct LockJob {
        std::shared_ptr<const walletopening::Session::Action> action;
        QStringList ids;
        std::shared_ptr<const Selection> marks_at_start;
        std::vector<COutPoint> targets;
        std::vector<LockItemOutcome> items;
        size_t cursor{0}, requested{0}, changed{0};
        bool prepared{false}, locked{false}, from_marks{false};
        bool failed{false}, uncertain{false}, already_locked{false};
        std::function<void(LockOutcome)> done;
    };

    const std::shared_ptr<walletopening::Session> opening;
    std::function<void(ViewDelivery)> notify;
    std::atomic_bool closed{false};
    std::shared_ptr<const Inventory> inventory;
    Controls controls;
    std::deque<std::shared_ptr<LockJob>> locks;
    std::optional<ViewDelivery> pending_delivery;
    bool lock_in_flight{false}, read_in_flight{false};
    bool read_dirty{false}, view_dirty{false}, read_failed{false};
    quint64 read_requested_seq{0}, read_completed_seq{0};

    Backend(std::shared_ptr<walletopening::Session> owner, std::function<void(ViewDelivery)> on_view)
        : opening(std::move(owner)), notify(std::move(on_view)) {}

    void initialize(Controls initial, quint64 read_seq) {
        if (closed.load()) return;
        controls = std::move(initial);
        read_requested_seq = std::max(read_requested_seq, read_seq);
        read_dirty = true;
        pump();
    }

    void requestRead(quint64 seq) {
        if (closed.load()) return;
        read_requested_seq = std::max(read_requested_seq, seq);
        read_dirty = true;
        pump();
    }

    void setControls(Controls next) {
        if (closed.load()) return;
        controls = std::move(next);
        view_dirty = true;
        pump();
    }

    void enqueueLock(std::shared_ptr<LockJob> job) {
        locks.push_back(std::move(job));
        pump();
    }

    void retryDelivery() {
        if (closed.load() || !pending_delivery) return;
        auto delivery = *pending_delivery;
        try {
            notify(std::move(delivery));
            pending_delivery.reset();
        } catch (...) {
            // Retain pending_delivery until the next retryUpdates().
        }
    }

private:
    void prepareLockJob(LockJob& job) {
        job.prepared = true;
        if (job.from_marks) {
            job.requested = job.marks_at_start ? job.marks_at_start->size() : 0;
            if (!job.marks_at_start || job.marks_at_start->empty()) {
                job.failed = true;
                return;
            }
            for (const auto& target : *job.marks_at_start) {
                const QString id = QString::fromStdString(target.hash.GetHex()) + ":" + QString::number(target.n);
                job.items.push_back({id, target, LockItemOutcome::State::NotAttempted});
                if (!inventory || !inventory->outpoints.contains(target)) {
                    job.items.back().state = LockItemOutcome::State::Failed;
                    job.failed = true;
                    continue;
                }
                job.targets.push_back(target);
            }
            if (job.failed) job.targets.clear();
            return;
        }
        const std::set<QString> requested{job.ids.begin(), job.ids.end()};
        job.requested = requested.size();
        if (requested.empty()) {
            job.failed = true;
            return;
        }
        if (!inventory) {
            for (const auto& id : requested) job.items.push_back({id, {}, LockItemOutcome::State::Failed});
            job.failed = true;
            return;
        }
        for (const auto& id : requested) {
            const auto found = inventory->by_id.find(id);
            if (found == inventory->by_id.end()) {
                job.items.push_back({id, {}, LockItemOutcome::State::Failed});
                job.failed = true;
                continue;
            }
            const auto target = inventory->coins[found->second].outpoint;
            job.items.push_back({id, target, LockItemOutcome::State::NotAttempted});
            job.targets.push_back(target);
        }
        if (job.failed) job.targets.clear();
    }

    void finishLock() {
        auto job = std::move(locks.front());
        locks.pop_front();
        // A moved-from std::function may retain its inline callable (libc++).
        // Extract values and clear the job before publishing the outcome so
        // completion never keeps its own cleanup hold alive.
        auto done = std::exchange(job->done, {});
        LockOutcome outcome{
            job->failed, job->uncertain, job->already_locked,
            job->locked, job->from_marks,
            job->requested, job->changed, std::move(job->items)};
        job->action.reset();
        job->marks_at_start.reset();
        std::vector<COutPoint>{}.swap(job->targets);
        job.reset();
        done(std::move(outcome));
        if (locks.empty() && !closed.load()) read_dirty = true;
    }

    void deliverView(ViewDelivery delivery) {
        if (closed.load()) return;
        pending_delivery = std::move(delivery);
        retryDelivery();
    }

    void deliverBuiltView() {
        if (closed.load()) return;
        if (!inventory) {
            deliverView({nullptr, read_completed_seq, controls.seq, read_failed});
            return;
        }
        try {
            if (inventory->coins.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
                throw std::runtime_error{"Coin inventory exceeds Qt model index range"};
            }
            const auto current_inventory = inventory;
            const auto current_controls = controls;
            const auto read_seq = read_completed_seq;
            auto result = walletopening::DeleteOffGui<View>(opening, [&] {
                auto view = std::make_unique<View>();
                view->inventory = current_inventory;
                view->read_seq = read_seq;
                view->controls_seq = current_controls.seq;
                for (const auto& coin : current_inventory->coins) {
                    if (!current_controls.search.isEmpty() &&
                        !coin.note.contains(current_controls.search, Qt::CaseInsensitive) &&
                        !coin.address.contains(current_controls.search, Qt::CaseInsensitive) &&
                        !coin.id.contains(current_controls.search, Qt::CaseInsensitive)) continue;
                    if ((current_controls.filter == "locked" && !coin.locked) ||
                        (current_controls.filter == "spendable" && coin.locked)) continue;
                    if ((current_controls.min >= 0 && coin.amount < current_controls.min) ||
                        (current_controls.max >= 0 && coin.amount > current_controls.max)) continue;
                    auto row = coin;
                    const QLocale& names = current_controls.names_locale;
                    const QLocale& regional = current_controls.regional_locale;
                    row.group = current_controls.group == "address" ? coin.address
                        : LocaleFormat::latinDigits(names.toString(
                            coin.date.date(),
                            QmlWordDateFormat(current_controls.group == "month" ? QmlWordDate::MonthYear : QmlWordDate::Long, names, regional)), names);
                    view->rows.push_back(std::move(row));
                }
                std::sort(view->rows.begin(), view->rows.end(), [&](const Coin& x, const Coin& y) {
                    if (current_controls.group == "address" && x.address != y.address) return x.address < y.address;
                    if (current_controls.group == "month" || current_controls.group == "date") {
                        const auto format = current_controls.group == "month" ? "yyyyMM" : "yyyyMMdd";
                        const auto xm = x.date.toString(format), ym = y.date.toString(format);
                        if (xm != ym) return current_controls.descending ? xm > ym : xm < ym;
                    }
                    int cmp{0};
                    if (current_controls.sort == "amount") cmp = x.amount < y.amount ? -1 : x.amount > y.amount ? 1 : 0;
                    else if (current_controls.sort == "label") cmp = QString::localeAwareCompare(x.note.toCaseFolded(), y.note.toCaseFolded());
                    else cmp = x.date < y.date ? -1 : x.date > y.date ? 1 : 0;
                    return cmp == 0 ? x.outpoint < y.outpoint : current_controls.descending ? cmp > 0 : cmp < 0;
                });
                for (size_t row{0}; row < view->rows.size(); ++row) {
                    auto& value = view->rows[row];
                    value.first = row == 0 || view->rows[row - 1].group != value.group;
                    value.last = row + 1 == view->rows.size() || view->rows[row + 1].group != value.group;
                }
                return view;
            });
            if (!result) throw std::runtime_error{"Coin view cleanup could not be reserved"};
            deliverView({std::move(result), read_completed_seq, controls.seq, read_failed});
        } catch (...) {
            deliverView({nullptr, read_completed_seq, controls.seq, true});
        }
    }

    void completeRead(quint64 seq, std::shared_ptr<const Inventory> snapshot, bool failed) {
        read_in_flight = false;
        if (!locks.empty()) {
            // A lock job arrived while this read ran; discard the pre-lock
            // inventory and execute pending locks even if the GUI closed.
            if (!closed.load()) read_dirty = true;
            pump();
            return;
        }
        if (closed.load()) return;
        read_completed_seq = std::max(read_completed_seq, seq);
        if (!failed && snapshot) {
            inventory = std::move(snapshot);
            read_failed = false;
        } else {
            read_failed = true;
        }
        if (read_dirty) {
            // A newer update() arrived while this read was in flight; run the
            // follow-up read immediately instead of publishing a stale view.
            pump();
            return;
        }
        view_dirty = false;
        if (!failed && inventory) {
            deliverBuiltView();
        } else {
            deliverView({nullptr, read_completed_seq, controls.seq, true});
        }
    }

    void pump() {
        while (!locks.empty()) {
            if (lock_in_flight || read_in_flight) return;
            const auto job = locks.front();
            if (!job->prepared) prepareLockJob(*job);
            if (job->failed || job->cursor == job->targets.size()) {
                finishLock();
                continue;
            }
            const auto self = shared_from_this();
            const auto begin = job->cursor;
            const auto end = std::min(begin + 32, job->targets.size());
            const auto accepted = opening->perform(job->action, [job, begin, end](interfaces::Wallet& wallet) {
                Chunk result;
                result.items.reserve(end - begin);
                for (auto i = begin; i < end; ++i) {
                    auto item = job->items[i];
                    try {
                        const auto& target = job->targets[i];
                        if (job->locked) {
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
                                result.already_locked |= already_locked;
                                result.failed = true;
                                result.items.push_back(std::move(item));
                                continue;
                            }
                        }
                        if (job->locked ? wallet.lockCoin(target, true) : wallet.unlockCoin(target)) {
                            item.state = LockItemOutcome::State::Changed;
                            ++result.changed;
                        } else {
                            item.state = LockItemOutcome::State::Failed;
                            result.failed = true;
                        }
                    } catch (...) {
                        item.state = LockItemOutcome::State::Unknown;
                        result.uncertain = true;
                    }
                    result.items.push_back(std::move(item));
                    if (result.uncertain) break;
                }
                return result;
            }, [self, job, begin](Chunk result) {
                self->lock_in_flight = false;
                job->cursor = begin + result.items.size();
                job->changed += result.changed;
                for (size_t i = 0; i < result.items.size(); ++i) job->items[begin + i] = std::move(result.items[i]);
                job->failed |= result.failed;
                job->uncertain |= result.uncertain;
                job->already_locked |= result.already_locked;
                if (result.uncertain) self->finishLock();
                self->pump();
            }, [self, job, begin, end](std::exception_ptr) {
                self->lock_in_flight = false;
                for (auto i = begin; i < end; ++i) job->items[i].state = LockItemOutcome::State::Unknown;
                job->cursor = end;
                job->uncertain = true;
                self->finishLock();
                self->pump();
            });
            if (accepted) {
                lock_in_flight = true;
                return;
            }
            job->failed = true;
            finishLock();
        }
        if (lock_in_flight || read_in_flight || closed.load()) return;
        if (read_dirty) {
            const auto seq = read_requested_seq;
            read_dirty = false;
            read_in_flight = true;
            const auto self = shared_from_this();
            const auto submitted = opening->statusPost(execution::Queue::Core)(execution::MakeTask(
                [opening = opening, self] {
                    if (self->closed.load()) throw execution::NotStarted{execution::NotStarted::Cause::Cancelled};
                    auto value = opening->readOnStrand([&](interfaces::Wallet& wallet) {
                        auto snapshot = walletopening::DeleteOffGui<Inventory>(opening, [&] {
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
                [self, seq](std::shared_ptr<const Inventory> snapshot) {
                    self->completeRead(seq, std::move(snapshot), false);
                },
                [self, seq](std::exception_ptr) {
                    self->completeRead(seq, nullptr, true);
                }));
            if (!submitted) {
                read_in_flight = false;
                read_completed_seq = std::max(read_completed_seq, seq);
                read_failed = true;
                view_dirty = false;
                deliverView({nullptr, read_completed_seq, controls.seq, true});
            }
            return;
        }
        if (view_dirty) {
            view_dirty = false;
            if (inventory) deliverBuiltView();
            else if (read_failed) deliverView({nullptr, read_completed_seq, controls.seq, true});
        }
    }
};

struct CoinsListModel::Disposed {
    std::shared_ptr<Backend> backend;
    std::shared_ptr<Rows> rows;
    std::unique_ptr<coinselection::Session> session;
    std::shared_ptr<const Inventory> inventory;
    std::shared_ptr<const View> target, published;
    std::deque<LockCommand> locks;
    std::shared_ptr<execution::AsyncCommand<LockOutcome>> last_lock;
};

CoinsListModel::CoinsListModel(WalletModel* parent) : QAbstractListModel(parent), m_wallet_model(parent)
{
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

CoinsListModel::Controls CoinsListModel::currentControls(quint64 seq) const
{
    return {m_search, m_sort, m_filter, m_group, m_min_amount, m_max_amount, m_descending, seq,
            QmlUtil::GregorianLocale(QmlNamesLocale()), QmlUtil::GregorianLocale()};
}

void CoinsListModel::setOpening(std::shared_ptr<walletopening::Session> opening, guithread::Post post)
{
    if (m_stopping || !opening || (m_opening && m_opening != opening) || m_backend) return;
    m_opening = std::move(opening);
    m_post = std::move(post);
    if (!m_post) m_post = guithread::QueuedPost();
    const QPointer<CoinsListModel> observer{this};
    const auto session = m_opening;
    try {
        auto disposed = walletopening::DeleteOffGui<Disposed>(session, [] { return std::make_unique<Disposed>(); });
        if (!disposed) throw std::runtime_error{"Coin cleanup could not be reserved"};
        auto rows = walletopening::DeleteOffGui<Rows>(session, [] { return std::make_unique<Rows>(); });
        if (!rows) throw std::runtime_error{"Coin display cleanup could not be reserved"};
        auto selection_session = std::make_unique<coinselection::Session>([session](Selection values) {
            return walletopening::DeleteOffGui<Selection>(session, [values = std::move(values)]() mutable {
                return std::make_unique<Selection>(std::move(values));
            });
        });
        if (!selection_session->ready()) throw std::runtime_error{"Coin selection cleanup could not be reserved"};
        auto backend = std::make_shared<Backend>(session, [post = m_post, observer](ViewDelivery delivery) {
            post([observer, delivery = std::move(delivery)]() mutable {
                if (observer) observer->applyViewDelivery(std::move(delivery));
            });
        });
        const auto controls_seq = m_controls_requested + 1;
        const auto read_seq = m_read_requested + 1;
        auto initial_controls = currentControls(controls_seq);
        if (!session->postDomain([backend, initial_controls = std::move(initial_controls), read_seq]() mutable {
                backend->initialize(std::move(initial_controls), read_seq);
            }, execution::WorkClass::Read)) {
            throw std::runtime_error{"Coin refresh could not be scheduled"};
        }
        m_stopped = std::move(disposed);
        m_rows = std::move(rows);
        m_session = std::move(selection_session);
        m_backend = std::move(backend);
        m_controls_requested = controls_seq;
        m_read_requested = read_seq;
        Q_EMIT viewChanged();
    } catch (...) {
        if (!observer || m_stopping) return;
        m_backend.reset();
        m_rows.reset();
        m_session.reset();
        m_stopped.reset();
        setReadError(tr("Wallet coin services could not be initialized."));
    }
}

void CoinsListModel::close()
{
    if (m_stopping) return;
    m_stopping = true;
    ++m_recheck_turn;
    m_read_delivered = m_read_requested;
    m_controls_delivered = m_controls_requested;
    if (m_backend) m_backend->closed.store(true);
    if (!m_changing_rows) cleanupValues();
}

void CoinsListModel::cleanupValues()
{
    if (auto disposed = std::move(m_stopped)) {
        disposed->backend = std::move(m_backend);
        disposed->rows = std::move(m_rows);
        disposed->session = std::move(m_session);
        disposed->inventory = std::move(m_inventory);
        disposed->target = std::move(m_target);
        disposed->published = std::move(m_published_view);
        disposed->locks = std::move(m_lock_commands);
        disposed->last_lock = std::move(m_last_lock);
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
    return parent.isValid() || !m_rows ? 0 : m_rows->count();
}

QVariant CoinsListModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.model() != this || index.column() != 0 || index.row() < 0 || index.row() >= rowCount()) return {};
    const auto& coin = *m_rows->at(index.row())->value;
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
    if (m_stopping || !m_backend || !m_opening || !m_opening->available()) return;
    const auto next_seq = m_read_requested + 1;
    if (!m_opening->postDomain([backend = m_backend, next_seq] { backend->requestRead(next_seq); },
                               execution::WorkClass::Read)) {
        setReadError(tr("Wallet coins could not be refreshed."));
        return;
    }
    m_read_requested = next_seq;
    Q_EMIT viewChanged();
}

void CoinsListModel::rebuildView()
{
    if (m_stopping || !m_backend || !m_opening) return;
    const auto next_seq = m_controls_requested + 1;
    auto controls = currentControls(next_seq);
    if (!m_opening->postDomain([backend = m_backend, controls = std::move(controls)]() mutable {
            backend->setControls(std::move(controls));
        }, execution::WorkClass::Read)) {
        setReadError(tr("Wallet coins could not be refreshed."));
        return;
    }
    ++m_recheck_turn;
    m_target.reset();
    m_controls_requested = next_seq;
    Q_EMIT viewChanged();
}

void CoinsListModel::applyViewDelivery(ViewDelivery delivery)
{
    if (m_stopping || !m_backend) return;
    if (delivery.read_seq < m_read_requested || delivery.controls_seq != m_controls_requested) return;
    const QPointer<CoinsListModel> guard{this};
    const auto error = delivery.failed ? tr("Wallet coins could not be refreshed.") : QString{};
    setReadError(error);
    if (!guard || m_stopping) return;
    if (!delivery.view) {
        m_read_delivered = std::max(m_read_delivered, delivery.read_seq);
        m_controls_delivered = std::max(m_controls_delivered, delivery.controls_seq);
        Q_EMIT viewChanged();
        return;
    }
    m_target = std::move(delivery.view);
    m_insert_cursor = 0;
    const auto turn = ++m_recheck_turn;
    Q_EMIT viewChanged();
    if (!guard || m_stopping || turn != m_recheck_turn) return;
    recheck(turn);
}

void CoinsListModel::recheck(quint64 turn)
{
    if (m_stopping || m_changing_rows || turn != m_recheck_turn || !m_target) return;
    const QPointer<CoinsListModel> guard{this};
    const auto target = m_target;
    const auto rows = m_rows;
    if (target->read_seq < m_read_requested || target->controls_seq != m_controls_requested) {
        m_target.reset();
        ++m_recheck_turn;
        return;
    }
    int size_limit{32};
    // Place target rows top-down first so visible rows populate on the first
    // GUI turn and disjoint filter transitions never briefly drain to 0 rows.
    const int target_count = static_cast<int>(target->rows.size());
    while (size_limit > 0 && m_insert_cursor < target_count) {
        const int row = m_insert_cursor++;
        --size_limit;
        const auto value = std::shared_ptr<const Coin>{target, &target->rows[row]};
        const auto found = rows->by_id.find(value->id);
        if (found == rows->by_id.end()) {
            m_changing_rows = true;
            beginInsertRows({}, row, row);
            if (!guard) return;
            rows->add(row, value);
            endInsertRows();
            if (!guard) return;
            m_changing_rows = false;
            if (m_stopping) { cleanupValues(); return; }
            if (turn != m_recheck_turn) return;
        } else {
            const int from = rows->rank(found->second);
            if (from != row) {
                m_changing_rows = true;
                beginMoveRows({}, from, from, {}, from < row ? row + 1 : row);
                if (!guard) return;
                rows->move(from, row);
                endMoveRows();
                if (!guard) return;
                m_changing_rows = false;
                if (m_stopping) { cleanupValues(); return; }
                if (turn != m_recheck_turn) return;
            }
            auto* node = rows->at(row);
            if (*node->value != *value) {
                node->value = value;
                Q_EMIT dataChanged(index(row), index(row));
                if (!guard || m_stopping || turn != m_recheck_turn) return;
            } else {
                node->value = value;
            }
        }
    }
    while (size_limit > 0 && m_insert_cursor >= target_count && rows->count() > target_count) {
        const int row = rows->count() - 1;
        --size_limit;
        m_changing_rows = true;
        beginRemoveRows({}, row, row);
        if (!guard) return;
        rows->erase(row);
        endRemoveRows();
        if (!guard) return;
        m_changing_rows = false;
        if (m_stopping) { cleanupValues(); return; }
        if (turn != m_recheck_turn) return;
    }
    if (m_insert_cursor < target_count || rows->count() > target_count) {
        try {
            m_post([guard, turn] { if (guard) guard->recheck(turn); });
        } catch (...) {
            setReadError(tr("Coin list is still updating."));
        }
        return;
    }
    if (target->read_seq < m_read_requested || target->controls_seq != m_controls_requested) {
        m_target.reset();
        ++m_recheck_turn;
        return;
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
    m_published_view = target;
    m_read_delivered = std::max(m_read_delivered, target->read_seq);
    m_controls_delivered = std::max(m_controls_delivered, target->controls_seq);
    m_target.reset();
    if (marks_changed) { Q_EMIT marksChanged(); if (!guard || m_stopping) return; }
    Q_EMIT coinCountChanged(); if (!guard || m_stopping) return;
    Q_EMIT selectedCoinsCountChanged(); if (!guard || m_stopping) return;
    if (selection_changed) { Q_EMIT selectionSnapshotChanged(); if (!guard || m_stopping) return; }
    Q_EMIT viewChanged();
}

void CoinsListModel::retryUpdates()
{
    if (m_stopping) return;
    const QPointer<CoinsListModel> guard{this};
    publishLocks();
    if (!guard || m_stopping) return;
    if (m_target) recheck(m_recheck_turn);
    if (!guard || m_stopping) return;
    if (m_backend && m_opening) {
        m_opening->postDomain([backend = m_backend] { backend->retryDelivery(); }, execution::WorkClass::Read);
    }
}

void CoinsListModel::setSearchText(const QString& v) { if (m_search != v) { m_search = v; rebuildView(); } }
void CoinsListModel::setSortBy(const QString& v) { if ((v == "date" || v == "amount" || v == "label") && m_sort != v) { m_sort = v; rebuildView(); } }
void CoinsListModel::setSortDescending(bool v) { if (m_descending != v) { m_descending = v; rebuildView(); } }
void CoinsListModel::setFilter(const QString& v) { if ((v == "all" || v == "spendable" || v == "locked") && m_filter != v) { m_filter = v; rebuildView(); } }
void CoinsListModel::setGroupBy(const QString& v) { if ((v == "date" || v == "month" || v == "address") && m_group != v) { m_group = v; rebuildView(); } }
void CoinsListModel::setMinAmount(qint64 v) { v = v < 0 ? -1 : v; if (m_min_amount != v) { m_min_amount = v; rebuildView(); } }
void CoinsListModel::setMaxAmount(qint64 v) { v = v < 0 ? -1 : v; if (m_max_amount != v) { m_max_amount = v; rebuildView(); } }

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
    if (!m_rows || m_rows->count() == 0) return;
    std::vector<COutPoint> changed;
    std::set_symmetric_difference(before.begin(), before.end(), after.begin(), after.end(), std::back_inserter(changed));
    if (changed.empty()) return;
    const QPointer<CoinsListModel> guard{this};
    if (changed.size() > 32) {
        Q_EMIT dataChanged(index(0), index(m_rows->count() - 1), {role});
        return;
    }
    for (const auto& outpoint : changed) {
        const QString id = QString::fromStdString(outpoint.hash.GetHex()) + ":" + QString::number(outpoint.n);
        const auto found = m_rows->by_id.find(id);
        if (found == m_rows->by_id.end()) continue;
        const int row = m_rows->rank(found->second);
        Q_EMIT dataChanged(index(row), index(row), {role});
        if (!guard || m_stopping || !m_rows) return;
    }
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
    if (m_stopping || !m_rows || row < 0 || row >= rowCount()) return;
    applySelectionAction(coinselection::Session::Action::Toggle, m_rows->at(row)->value->outpoint);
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

bool CoinsListModel::clearMarks()
{
    return applyMark({});
}

void CoinsListModel::beginSelection()
{
    applySelectionAction(coinselection::Session::Action::Begin);
}

void CoinsListModel::applySelection()
{
    applySelectionAction(coinselection::Session::Action::Apply);
}

void CoinsListModel::cancelSelection()
{
    applySelectionAction(coinselection::Session::Action::Cancel);
}

bool CoinsListModel::setManualInputSelection(const bool manual)
{
    if (m_stopping || !m_session || !m_opening || !m_opening->available()) return false;
    if (!selectionPending() && manual == manualInputSelection() &&
        (manual || !m_session->selection() || m_session->selection()->empty())) return true;
    return applySelectionAction(manual ? coinselection::Session::Action::ChooseManual
                                       : coinselection::Session::Action::ChooseAutomatic);
}

bool CoinsListModel::setCoinsLocked(const QStringList& ids, bool locked)
{
    return lockCoins(ids, locked, false);
}

bool CoinsListModel::lockMarkedCoins(bool locked)
{
    return lockCoins({}, locked, true);
}

bool CoinsListModel::lockCoins(const QStringList& ids, bool locked, bool marked)
{
    if (m_stopping) return false;
    const auto refuse = [&] {
        m_lock_error = marked || ids.size() != 1 ? tr("Some coins could not be updated. Try again.") : tr("This coin could not be updated. Try again.");
        Q_EMIT lockOperationChanged();
        return false;
    };
    if (!m_backend || !m_session || !m_opening || !m_opening->available() || (!marked && ids.empty()) || m_lock_commands.size() >= 16) return refuse();
    const auto action = m_opening->startAction();
    if (!action) return refuse();
    const auto marks_at_start = marked ? m_session->marks() : std::shared_ptr<const Selection>{};
    auto job = walletopening::DeleteOffGui<Backend::LockJob>(m_opening, [&] {
        auto next = std::make_unique<Backend::LockJob>();
        next->action = action;
        next->ids = ids;
        next->marks_at_start = marks_at_start;
        next->locked = locked;
        next->from_marks = marked;
        return next;
    });
    if (!job) return refuse();
    const QPointer<CoinsListModel> guard{this};
    auto command = std::make_shared<execution::AsyncCommand<LockOutcome>>(
        [post = m_post, guard] { post([guard] { if (guard) guard->publishLocks(); }); });
    if (!command->startWith([opening = m_opening, backend = m_backend, job = std::move(job)](auto done, auto failed) mutable {
        return opening->postDomain([backend, job = std::move(job), done = std::move(done), failed = std::move(failed)]() mutable {
            try {
                job->done = std::move(done);
                backend->enqueueLock(std::move(job));
            } catch (...) {
                failed(std::current_exception());
            }
        }, execution::WorkClass::Action);
    })) return refuse();
    if (m_lock_commands.empty()) m_lock_error.clear();
    m_last_lock = command;
    m_lock_commands.push_back({std::move(command)});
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
    Q_EMIT lockOperationChanged();
    if (guard && !m_stopping) Q_EMIT selectionSnapshotChanged();
    return true;
}

void CoinsListModel::publishLocks()
{
    if (m_stopping) return;
    const QPointer<CoinsListModel> guard{this};
    bool consumed{false};
    bool selection_changed{false}, marks_changed{false};
    while (!m_lock_commands.empty()) {
        const auto result = m_lock_commands.front().operation->result();
        if (!result) break;
        m_lock_commands.pop_front();
        consumed = true;
        bool uncertain = result->error || !result->value || result->value->uncertain;
        if (!result->error && result->value && m_session) {
            const auto& outcome = *result->value;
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
        else if (result->value->already_locked) m_lock_error = tr("Some coins were already locked. Unlock them before requesting a persistent lock.");
        else if (result->value->failed) m_lock_error = tr("Some coin lock changes could not be saved. Refresh before retrying.");
    }
    if (!consumed) return;
    if (m_lock_commands.empty() && m_wallet_model) m_wallet_model->scheduleFeeEstimates();
    if (!guard || m_stopping) return;
    Q_EMIT lockOperationChanged();
    if (!guard || m_stopping) return;
    if (marks_changed) { Q_EMIT marksChanged(); if (!guard || m_stopping) return; }
    if (selection_changed) { Q_EMIT selectedCoinsCountChanged(); if (!guard || m_stopping) return; }
    Q_EMIT selectionSnapshotChanged();
}
