// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/walletopening.h>
#include <qml/core_settings.h>
#include <qml/executor.h>
#include <qml/offguideleter.h>

#include <common/args.h>
#include <interfaces/chain.h>
#include <addresstype.h>
#include <interfaces/node.h>
#include <outputtype.h>
#include <script/descriptor.h>
#include <script/signingprovider.h>
#include <univalue.h>
#include <base58.h>
#include <pubkey.h>
#include <qml/util.h>

#include <QString>
#include <QUrl>
#include <QRegularExpression>
#include <QVariantMap>

#include <algorithm>
#include <array>
#include <tuple>
#include <cassert>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace walletopening {
namespace {
thread_local const Session* g_active_core_session{nullptr};

class ActiveStrandScope {
public:
    explicit ActiveStrandScope(const Session* session)
        : m_previous(std::exchange(g_active_core_session, session)) {}
    ~ActiveStrandScope() { g_active_core_session = m_previous; }
    ActiveStrandScope(const ActiveStrandScope&) = delete;
    ActiveStrandScope& operator=(const ActiveStrandScope&) = delete;
private:
    const Session* m_previous;
};
} // namespace

struct Session::Resources {
    std::unique_ptr<interfaces::Wallet> wallet;
    std::shared_ptr<interfaces::Wallet> shared_wallet;
    std::unique_ptr<interfaces::Handler> unload_handler;
    std::vector<std::unique_ptr<interfaces::Handler>> handlers;
    std::shared_ptr<Session> stop_owner;
    bool acquired{false};

    interfaces::Wallet* get() const { return wallet ? wallet.get() : shared_wallet.get(); }
};

Metadata Session::readMetadata(interfaces::Wallet& wallet, bool refresh_descriptors)
{
    auto name = wallet.getWalletName();
    if (name.size() > 32'768) throw std::length_error("Wallet name is too long");
    auto saved = m_preferences.read ? m_preferences.read(name) : std::string{};
    // IDs are a closed vocabulary; never copy arbitrary persistent input into
    // the bounded metadata transport. Invalid values use the supported default.
    if (saved != "bech32m" && saved != "bech32" && saved != "p2sh-segwit" && saved != "legacy") saved.clear();
    // Core resolves -addresstype into the wallet's default type; only an
    // explicit setting overrides the app's own Taproot default.
    std::string configured{gArgs.IsArgSet("-addresstype") ? FormatOutputType(wallet.getDefaultAddressType()) : std::string{}};
    Metadata metadata{std::move(name), wallet.privateKeysDisabled(), wallet.hasExternalSigner(), wallet.isCrypted(), wallet.isLocked(),
            wallet.canGetAddresses(), wallet.taprootEnabled(), std::move(saved), std::move(configured), unavailableReceiveTypes()};
    if (m_preferences.descriptors) {
        CachedDescriptors cached;
        bool need_read{refresh_descriptors};
        {
            std::lock_guard lock{m_mutex};
            cached = m_cached_descriptors;
            if (!m_cached_descriptors.loaded) need_read = true;
        }
        if (need_read) {
            if (const auto descriptors = m_preferences.descriptors(metadata.name)) {
                cached.loaded = true;
                cached.descriptor_types_known = true;
                cached.receive_types = ActiveOutputTypes(*descriptors, /*internal=*/false);
                cached.change_types = ActiveOutputTypes(*descriptors, /*internal=*/true);
                cached.change_type_fallback = ChangeTypeFallback(cached.change_types, gArgs.IsArgSet("-changetype"));
                cached.descriptor_exports = DescribeDescriptors(*descriptors);
                std::lock_guard lock{m_mutex};
                m_cached_descriptors = cached;
            } else if (!cached.loaded) {
                cached.loaded = true;
                std::lock_guard lock{m_mutex};
                m_cached_descriptors = cached;
            }
        }
        if (cached.descriptor_types_known) {
            metadata.descriptor_types_known = true;
            metadata.receive_types = std::move(cached.receive_types);
            metadata.change_types = std::move(cached.change_types);
            metadata.change_type_fallback = std::move(cached.change_type_fallback);
            metadata.descriptor_exports = std::move(cached.descriptor_exports);
        }
    }
    return metadata;
}

namespace {

constexpr uint64_t CLOSED_EPOCH{std::numeric_limits<uint64_t>::max()};
void AdvanceEpoch(std::atomic<uint64_t>& epoch)
{
    auto old = epoch.load();
    while (old != CLOSED_EPOCH && !epoch.compare_exchange_weak(old, old + 1)) {}
}

execution::SubmitResult PostUtility(execution::WorkerQueue& queue, std::function<void()> work)
{
    const bool accepted = queue.post([work = std::move(work)] {
        // These turns have no outcome callback. A failed turn must still
        // leave the worker available for the next one.
        try {
            work();
        } catch (...) {}
    });
    return {accepted ? execution::Rejection::None : execution::Rejection::Transport};
}
}

Session::Session(std::shared_ptr<std::atomic_bool> closed, Notify notify, Preferences preferences, Clock clock,
                 std::shared_ptr<std::atomic_bool> shutdown_gate, NativeEvents native_events, Queues queues)
    : m_closed(std::move(closed)), m_shutdown_gate(std::move(shutdown_gate)), m_notify(std::move(notify)), m_preferences(std::move(preferences)), m_clock(std::move(clock)), m_native_events(std::move(native_events)),
      m_cleanup_queue(std::move(queues.cleanup)), m_core_queue(std::move(queues.core)), m_outcomes(std::move(queues.outcomes)),
      m_io_queue(queues.io ? queues.io : m_outcomes),
      m_native_deleter(std::make_shared<execution::OffGuiDeleter>(queues.native_cleanup ? queues.native_cleanup : m_cleanup_queue)),
      m_stop_work(std::move(queues.stop_work))
{
    assert(m_cleanup_queue && m_core_queue && m_outcomes && m_io_queue && m_stop_work);
}

Session::Start Session::start(const std::shared_ptr<interfaces::Wallet>& wallet)
{
    return startWith([&](Resources& resources) { resources.shared_wallet = wallet; });
}

Session::Start Session::start(std::unique_ptr<interfaces::Wallet>& wallet, std::unique_ptr<interfaces::Handler>& unload_handler)
{
    return startWith([&](Resources& resources) {
        resources.wallet = std::move(wallet);
        resources.unload_handler = std::move(unload_handler);
    });
}

Session::Start Session::start(Source& source, std::unique_ptr<interfaces::Handler>& unload_handler)
{
    if (auto* wallet = std::get_if<std::unique_ptr<interfaces::Wallet>>(&source)) return start(*wallet, unload_handler);
    auto& wallet = std::get<std::shared_ptr<interfaces::Wallet>>(source);
    return startWith([&](Resources& resources) {
        resources.shared_wallet = std::move(wallet);
        resources.unload_handler = std::move(unload_handler);
    });
}

void Session::cleanupUnclaimed(Source& source, std::unique_ptr<interfaces::Handler>& unload_handler)
{
    struct UnclaimedWallet {
        Source source;
        std::unique_ptr<interfaces::Handler> handler;

        ~UnclaimedWallet()
        {
            try {
                if (handler) handler->disconnect();
            } catch (...) {
                // Release both handles even when disconnection fails.
            }
        }
    };
    auto unclaimed = std::make_shared<UnclaimedWallet>();
    unclaimed->source = std::move(source);
    unclaimed->handler = std::move(unload_handler);
    auto held = holdDeletionOn(m_native_deleter, [unclaimed]() mutable { unclaimed.reset(); });
    unclaimed.reset();
    held.reset();
}

Session::Start Session::startWith(const std::function<void(Resources&)>& acquire)
{
    const auto self = shared_from_this();
    std::shared_ptr<Resources> resources;
    {
        std::lock_guard lock{m_mutex};
        if (m_started) return {{execution::Rejection::Invalid}, {}};
        if (m_drained || !updatesOpen()) return {{execution::Rejection::Closed}, {}};
        auto native = std::make_shared<Resources>();
        const auto weak = weak_from_this();
        auto hold = m_native_deleter->hold([weak, native] {
            if (!native->acquired) return;
            auto owner = std::exchange(native->stop_owner, {});
            if (!owner) owner = weak.lock();
            if (owner) {
                owner->completeStop(owner->cleanup(*native));
            } else {
                for (auto& handler : native->handlers) {
                    try { if (handler) handler->disconnect(); } catch (...) {}
                }
                native->handlers.clear();
                try { if (native->unload_handler) native->unload_handler->disconnect(); } catch (...) {}
                native->unload_handler.reset();
                native->wallet.reset();
                native->shared_wallet.reset();
            }
        });
        if (!hold) return {{execution::Rejection::Closed}, {}};
        resources = std::shared_ptr<Resources>{std::move(hold), native.get()};
        acquire(*resources);
        resources->acquired = true;
        m_resources = resources;
        m_refresh_pending = true;
        m_started = true;
    }
    auto client = borrowInternal();
    const auto started = read([self](interfaces::Wallet& value) {
        const auto weak = self->weak_from_this();
        auto& handlers = self->m_resources->handlers;
        handlers.push_back(value.handleStatusChanged([weak] { if (const auto owner = weak.lock()) owner->enqueueEvent(0); }));
        handlers.push_back(value.handleAddressBookChanged([weak](const CTxDestination&, const std::string&, bool, wallet::AddressPurpose, ChangeType) {
            if (const auto owner = weak.lock()) owner->enqueueEvent(1);
        }));
        handlers.push_back(value.handleTransactionChanged([weak](const Txid& id, ChangeType change) {
            if (const auto owner = weak.lock()) owner->enqueueEvent(2, id, change);
        }));
        handlers.push_back(value.handleCanGetAddressesChanged([weak] { if (const auto owner = weak.lock()) owner->enqueueEvent(0); }));
        handlers.push_back(value.handleUnload([weak] { if (const auto owner = weak.lock()) owner->enqueueEvent(3); }));
        // Incoming may have seen the only unload before this Session existed.
        // Its retained status check closes the subscription-installation gap.
        if (self->m_native_events.unloaded && self->m_native_events.unloaded->load()) {
            self->enqueueEvent(3);
            throw execution::NotStarted{execution::NotStarted::Cause::Cancelled};
        }
        return self->readMetadata(value, /*refresh_descriptors=*/true);
    }, [self](Metadata metadata) { self->refreshed(std::move(metadata), {}); }, [self](std::exception_ptr) {
        { std::lock_guard lock{self->m_mutex}; self->m_refresh_pending = false; }
        self->dispose();
        Update failed; failed.failed = true; self->publish(std::move(failed));
    });
    if (!started) {
        { std::lock_guard lock{m_mutex}; m_refresh_pending = false; }
        if (m_native_events.unloaded && m_native_events.unloaded->load()) {
            enqueueEvent(3);
        } else {
            dispose();
            Update failed; failed.failed = true; publish(std::move(failed));
        }
    }
    return {started, std::move(client)};
}

bool Session::hasNativeWallet() const
{
    std::lock_guard lock{m_mutex};
    return updatesOpen() && m_resources && m_resources->get();
}

std::shared_ptr<interfaces::Wallet> Session::borrowInternal() const
{
    std::lock_guard lock{m_mutex};
    if (!updatesOpen() || !m_resources || !m_resources->get()) return {};
    return {m_resources, m_resources->get()};
}

std::shared_ptr<interfaces::Wallet> Session::borrowForTesting() const
{
    return borrowInternal();
}

bool Session::onCoreStrand() const
{
    return g_active_core_session == this;
}

std::shared_ptr<interfaces::Wallet> Session::strandWallet() const
{
    if (!onCoreStrand()) {
        throw std::logic_error{"Wallet interface access must run on the owning Session's Core strand"};
    }
    return borrowInternal();
}

void Session::close()
{
    std::lock_guard lock{m_mutex};
    m_actions_closed.store(true);
    m_source_epoch->store(CLOSED_EPOCH);
}

bool Session::acceptAction()
{
    std::lock_guard lock{m_mutex};
    if (!available()) return false;
    ++m_consequences;
    return true;
}

std::function<bool(std::function<void()>)> Session::readPost()
{
    return [self = shared_from_this()](std::function<void()> work) {
        if (!work || !self->hasNativeWallet() || !self->updatesOpen()) return false;
        return self->m_core_queue->post([self, work = std::move(work)]() mutable {
            ActiveStrandScope active{self.get()};
            work();
        });
    };
}

std::function<bool(std::function<void()>)> Session::actionPost()
{
    return [self = shared_from_this()](std::function<void()> work) {
        if (!work) return false;
        auto action = self->startAction();
        if (!action) return false;
        return self->m_core_queue->post([self, action = std::move(action), work = std::move(work)]() mutable {
            ActiveStrandScope active{self.get()};
            work();
        });
    };
}

std::function<bool(std::function<void()>)> Session::actionPost(std::shared_ptr<const Action> action)
{
    return [self = shared_from_this(), action = std::move(action)](std::function<void()> work) {
        if (!work || !action || action->identity() != self->m_identity) return false;
        return self->m_core_queue->post([self, action, work = std::move(work)]() mutable {
            ActiveStrandScope active{self.get()};
            work();
        });
    };
}

std::shared_ptr<void> Session::holdDeletionOn(const std::shared_ptr<execution::OffGuiDeleter>& deleter,
                                              std::function<void()> on_delete)
{
    // A rejected callback can release an action and reenter releaseWork().
    // Keep its captures alive until the start lock has been released.
    auto dispose = std::make_shared<Notify>(std::move(on_delete));
    std::lock_guard lock{m_mutex};
    if (m_stop_requested) return {};
    auto held = deleter->hold([self = shared_from_this(), dispose] {
        try { (*dispose)(); } catch (...) {}
        *dispose = {};
        self->releaseWork();
    });
    if (held) ++m_work_references;
    return held;
}

uint64_t Session::transactionRevision() const
{
    std::lock_guard lock{m_mutex};
    return m_transaction_revision;
}

std::function<bool()> Session::statusGuard() const
{
    const auto epoch = m_source_epoch;
    const auto expected = epoch->load();
    return [epoch, expected, started = available(), closed = m_closed, shutdown = m_shutdown_gate, unloaded = m_native_events.unloaded] {
        return started && expected != CLOSED_EPOCH && epoch->load() == expected && !closed->load() && (!shutdown || !shutdown->load()) && (!unloaded || !unloaded->load());
    };
}

Session::Action::~Action()
{
    if (m_owner) m_owner->releaseWork();
}

std::shared_ptr<const Session::Action> Session::startAction()
{
    auto action = std::shared_ptr<Action>{new Action{m_identity}};
    std::lock_guard lock{m_mutex};
    if (!available() || !m_resources || !m_resources->get()) return {};
    action->m_owner = shared_from_this();
    ++m_work_references;
    ++m_consequences;
    return action;
}

void Session::releaseWork()
{
    std::function<void(Notify)> stop_work;
    {
        std::lock_guard lock{m_mutex};
        assert(m_work_references > 0);
        if (--m_work_references == 0 && m_stop_requested) stop_work = std::exchange(m_stop_work, {});
    }
    if (stop_work) drainWork(std::move(stop_work));
}

interfaces::Wallet& Session::nativeWallet() const
{
    if (!onCoreStrand()) {
        throw std::logic_error{"Wallet interface access must run on the owning Session's Core strand"};
    }
    std::lock_guard lock{m_mutex};
    auto* wallet = m_resources ? m_resources->get() : nullptr;
    if (!wallet) throw std::logic_error{"The wallet opening has no native wallet"};
    return *wallet;
}

execution::SubmitResult Session::postCoreWork(std::function<void()> run_on_core, std::function<void()> deliver_on_outcomes)
{
    if (!run_on_core) return {execution::Rejection::Invalid};
    if (m_outcomes->closed()) return {execution::Rejection::Closed};
    const auto self = shared_from_this();
    const bool accepted = m_core_queue->post([self, run = std::move(run_on_core), deliver = std::move(deliver_on_outcomes)]() mutable {
        {
            ActiveStrandScope active{self.get()};
            try { run(); } catch (...) {}
            run = {};
        }
        if (!deliver) return;
        auto slot = std::make_shared<std::function<void()>>(std::move(deliver));
        const bool delivered = self->m_outcomes->post([slot]() mutable {
            auto callback = std::exchange(*slot, {});
            if (callback) try { callback(); } catch (...) {}
        });
        if (!delivered) {
            self->m_outcomes->whenDrained([slot = std::move(slot)]() mutable {
                auto callback = std::exchange(*slot, {});
                if (callback) try { callback(); } catch (...) {}
            });
        }
    });
    if (!accepted) return {execution::Rejection::Transport};
    return {execution::Rejection::None};
}

execution::SubmitResult Session::planAction(const std::shared_ptr<const Action>& action,
                                        std::function<void()> work)
{
    if (!action || action->m_identity != m_identity) return {execution::Rejection::Invalid};
    auto run = [action, work = std::move(work)] { work(); };
    return PostUtility(*m_outcomes, std::move(run));
}

execution::SubmitResult Session::planIo(const std::shared_ptr<const Action>& action,
                                        std::function<void()> work)
{
    if (!action || action->m_identity != m_identity) return {execution::Rejection::Invalid};
    auto run = [action, work = std::move(work)] { work(); };
    return PostUtility(*m_io_queue, std::move(run));
}

void Session::onTransactions(Transactions consumer)
{
    Update seed;
    {
        std::lock_guard lock{m_mutex};
        m_transactions_consumer = consumer;
        seed.transaction_revision = m_transaction_revision;
        if (m_latest) seed.transactions = m_latest->transactions;
    }
    // Covers an event between native subscription and consumer installation,
    // including a Domain update that had already copied the old consumer.
    if (consumer && seed.transaction_revision && (!available() || !PostUtility(*m_outcomes, [self = shared_from_this(), consumer = std::move(consumer), seed] {
        if (self->available()) consumer(seed.transaction_revision, seed.transactions, true);
    }))) {
        {
            std::lock_guard lock{m_mutex};
            m_pending.rescan = true;
            m_pending.transaction_revision = m_transaction_revision;
            m_transactions_pending = true;
        }
        scheduleRefresh();
    }
}

void Session::requestClose()
{
    {
        std::lock_guard lock{m_mutex};
        if (available()) m_state.requestClose(m_consequences.load());
    }
    publishState();
}

void Session::answerClose(ClosePrompt question, bool accept)
{
    Answer answer{Answer::Ignored};
    {
        std::lock_guard lock{m_mutex};
        if (!available()) return;
        answer = m_state.answer(question, m_consequences.load(), accept);
        if (answer == Answer::Close) {
            m_closed->store(true);
            m_remove = true;
            m_pending = {};
        }
    }
    publishState();
}

void Session::dispose(bool remove_wallet)
{
    // Native incoming can report an unload while the model still needs to
    // stop its producers. The model calls stop() after that transfer.
    std::lock_guard lock{m_mutex};
    m_closed->store(true);
    m_remove |= remove_wallet;
    m_pending = {};
}

void Session::stop(bool remove_wallet, Notify done)
{
    std::function<void(Notify)> stop_work;
    {
        std::lock_guard lock{m_mutex};
        m_closed->store(true);
        m_remove |= remove_wallet;
        m_pending = {};
        if (!m_drained) {
            if (done) m_stop_callbacks.push_back(std::exchange(done, {}));
            m_stop_requested = true;
            // Accepted actions can still schedule follow-ups, and retained
            // values can still post their final cleanup on Utility.
            if (m_work_references == 0) stop_work = std::exchange(m_stop_work, {});
        }
    }
    if (stop_work) drainWork(std::move(stop_work));
    if (done) done();
}

void Session::drainWork(std::function<void(Notify)> stop_work)
{
    stop_work([self = shared_from_this()] {
        std::shared_ptr<Resources> resources;
        {
            std::lock_guard lock{self->m_mutex};
            resources = std::move(self->m_resources);
        }
        if (!resources) {
            self->completeStop(false);
            return;
        }
        // Keep Session alive through off-GUI cleanup without forming a cycle
        // while m_resources is still owned by Session.
        resources->stop_owner = self;
        // The last borrower releases the wallet on its cleanup worker.
    });
}

void Session::completeStop(bool failed)
{
    std::vector<Notify> callbacks;
    {
        std::lock_guard lock{m_mutex};
        m_closed->store(true);
        m_drained = true;
        callbacks.swap(m_stop_callbacks);
    }
    Update update;
    update.phase = Phase::Closed;
    update.failed = failed;
    publish(std::move(update));
    for (const auto& callback : callbacks) callback();
}

bool Session::cleanup(Resources& resources)
{
    m_closed->store(true);
    bool failed{false};
    for (auto& handler : resources.handlers) {
        try { if (handler) handler->disconnect(); } catch (...) { failed = true; }
    }
    resources.handlers.clear();
    bool remove;
    { std::lock_guard lock{m_mutex}; remove = m_remove; }
    try { if (auto* wallet = resources.get(); wallet && remove) wallet->remove(); } catch (...) { failed = true; }
    try { if (resources.unload_handler) resources.unload_handler->disconnect(); } catch (...) { failed = true; }
    resources.unload_handler.reset();
    resources.wallet.reset();
    resources.shared_wallet.reset();
    return failed;
}

void Session::enqueueEvent(int kind, const Txid& txid, ChangeType change)
{
    AdvanceEpoch(*m_source_epoch);
    if (kind == 3) m_native_events.observeUnload();
    std::shared_ptr<Resources> resources;
    {
        std::lock_guard lock{m_mutex};
        resources = m_resources;
    }
    if (kind == 3) {
        Update closing;
        {
            std::lock_guard lock{m_mutex};
            m_closed->store(true);
            m_pending = {};
            m_state.dispose();
            closing.unloaded = true;
            closing.phase = m_state.phase();
        }
        publish(std::move(closing));
        return;
    }
    if (!resources) {
        if (available()) { dispose(); Update failed; failed.failed = true; publish(std::move(failed)); }
        return;
    }
    {
        std::lock_guard lock{m_mutex};
        if (!updatesOpen()) return;
        if (kind == 4) m_metadata_dirty = true;
        else if (kind == 0) m_pending.status = true;
        else if (kind == 1) m_pending.addresses = true;
        else {
            m_transactions_pending = true;
            m_pending.transaction_revision = ++m_transaction_revision;
            if (m_pending.transactions.size() < 256 || m_pending.transactions.contains(txid)) m_pending.transactions[txid] = change;
            else m_pending.rescan = true;
        }
    }
    scheduleRefresh();
}

void Session::scheduleRefresh()
{
    Update events;
    bool refresh_descriptors{false};
    {
        std::lock_guard lock{m_mutex};
        if (!updatesOpen() || m_refresh_pending || m_clock() < m_retry_after) return;
        if (!m_metadata_dirty && !m_pending.status && !m_pending.addresses && !m_pending.rescan && m_pending.transactions.empty()) return;
        m_refresh_pending = true;
        events = std::exchange(m_pending, {});
        refresh_descriptors = std::exchange(m_metadata_dirty, false);
    }
    const auto self = shared_from_this();
    const bool transactions = events.rescan || !events.transactions.empty();
    const auto started = read([self, refresh_descriptors](interfaces::Wallet& wallet) { return self->readMetadata(wallet, refresh_descriptors); },
        [self, events = std::move(events)](Metadata metadata) mutable { self->refreshed(std::move(metadata), std::move(events)); },
        [self, transactions](std::exception_ptr) { self->refreshFailed(transactions); }, execution::WorkClass::Read);
    if (!started) refreshFailed(transactions);
}

void Session::refreshFailed(bool transactions)
{
    {
        std::lock_guard lock{m_mutex};
        m_refresh_pending = false;
        if (!updatesOpen()) return;
        // Recheck a failed/undelivered notice instead of dropping its
        // consequences. Retry only after the bounded backoff, on a new notice
        // or an explicit clock tick; never spin on start failure.
        m_pending.status = m_pending.addresses = true;
        m_pending.rescan |= transactions;
        if (transactions) m_pending.transaction_revision = m_transaction_revision;
        m_retry_after = m_clock() + std::chrono::seconds{std::min(30U, 1U << m_refresh_failures)};
        m_refresh_failures = std::min(5U, m_refresh_failures + 1);
    }
    Update update; update.failed = true; publish(std::move(update));
}

OutputType Session::preferredReceiveType(interfaces::Wallet& wallet) const
{
    const auto saved = m_preferences.read ? m_preferences.read(wallet.getWalletName()) : std::string{};
    const auto parsed = ParseOutputType(saved);
    // A saved choice wins, then an explicit -addresstype, then Taproot, the
    // app's own default (#932, #1137). Core's implicit default is not used.
    const OutputType preferred = parsed ? *parsed
        : gArgs.IsArgSet("-addresstype") ? wallet.getDefaultAddressType()
        : wallet.taprootEnabled() ? OutputType::BECH32M : wallet.getDefaultAddressType();
    std::lock_guard lock{m_receive_types_mutex};
    if (!(preferred == OutputType::BECH32M && !wallet.taprootEnabled()) && !m_unavailable_receive_types.contains(preferred)) {
        return preferred;
    }
    // #1088: fall back in the order Receive lists types. Without a Core
    // capability query, a type is only known unavailable once it has failed.
    for (const OutputType type : {OutputType::BECH32M, OutputType::BECH32, OutputType::P2SH_SEGWIT, OutputType::LEGACY}) {
        if (type == OutputType::BECH32M && !wallet.taprootEnabled()) continue;
        if (!m_unavailable_receive_types.contains(type)) return type;
    }
    return preferred;
}

void Session::markReceiveTypeUnavailable(OutputType type)
{
    std::lock_guard lock{m_receive_types_mutex};
    m_unavailable_receive_types.insert(type);
}

std::vector<std::string> Session::unavailableReceiveTypes() const
{
    std::lock_guard lock{m_receive_types_mutex};
    std::vector<std::string> ids;
    ids.reserve(m_unavailable_receive_types.size());
    for (const OutputType type : m_unavailable_receive_types) ids.push_back(FormatOutputType(type));
    return ids;
}

execution::SubmitResult Session::setReceivePreference(std::string type, std::shared_ptr<const Action> action, std::function<void(bool)> done)
{
    if (type != "bech32m" && type != "bech32" && type != "p2sh-segwit" && type != "legacy") return {execution::Rejection::Invalid};
    if (action && action->identity() != identity()) return {execution::Rejection::Invalid};
    const auto revision = ++m_preference_revision;
    const auto self = shared_from_this();
    const auto work = [self, type](interfaces::Wallet& wallet) {
        const bool supported = type != "bech32m" || wallet.taprootEnabled();
        const bool persisted = supported && self->m_preferences.write && self->m_preferences.write(wallet.getWalletName(), type);
        auto metadata = self->readMetadata(wallet, /*refresh_descriptors=*/false);
        const bool saved = persisted && metadata.receive_preference == type;
        return std::pair{std::move(metadata), saved};
    };
    const auto complete = [self, revision, done](std::pair<Metadata, bool> result) {
        const bool saved = result.second;
        Update update; update.metadata = std::move(result.first); update.preference_saved = result.second; update.preference_revision = revision;
        { std::lock_guard lock{self->m_mutex}; update.phase = self->m_state.phase(); update.question = self->m_state.question(); }
        self->publish(std::move(update));
        try { if (done) done(saved); } catch (...) { }
    };
    const auto failed = [self, revision, done](std::exception_ptr) {
        Update update; update.preference_saved = false; update.preference_revision = revision;
        { std::lock_guard lock{self->m_mutex}; update.phase = self->m_state.phase(); update.question = self->m_state.question(); }
        self->publish(std::move(update));
        try { if (done) done(false); } catch (...) { }
    };
    const auto submitted = action ? perform(action, work, complete, failed)
                                    : read(work, complete, failed, execution::WorkClass::Action);
    if (!submitted) {
        Update update; update.preference_saved = false; update.preference_revision = revision;
        publish(std::move(update));
    }
    return submitted;
}

void Session::refreshed(Metadata metadata, Update events)
{
    Transactions consumer;
    {
        std::lock_guard lock{m_mutex};
        m_refresh_pending = false; m_refresh_failures = 0; m_retry_after = {};
        consumer = m_transactions_consumer;
        events.phase = m_state.phase();
        events.question = m_state.question();
    }
    if (!available()) return;
    if (consumer && (!events.transactions.empty() || events.rescan)) consumer(events.transaction_revision, events.transactions, events.rescan);
    events.metadata = std::move(metadata);
    publish(std::move(events));
    scheduleRefresh();
}

void Session::publishState()
{
    Update update;
    {
        std::lock_guard lock{m_mutex};
        update.phase = m_state.phase();
        update.question = m_state.question();
    }
    publish(std::move(update));
}

void Session::publish(Update update)
{
    bool notify;
    {
        std::lock_guard lock{m_mutex};
        if (m_latest) {
            update.transaction_revision = std::max(update.transaction_revision, m_latest->transaction_revision);
            if (!update.metadata) update.metadata = std::move(m_latest->metadata);
            if (!update.preference_saved) {
                update.preference_saved = m_latest->preference_saved;
                update.preference_revision = m_latest->preference_revision;
            }
            for (const auto& [id, change] : m_latest->transactions) {
                if (update.transactions.size() < 256) update.transactions.try_emplace(id, change);
                else update.rescan = true;
            }
            update.addresses |= m_latest->addresses;
            update.status |= m_latest->status;
            update.rescan |= m_latest->rescan;
            update.unloaded |= m_latest->unloaded;
            update.failed |= m_latest->failed;
        }
        if (m_closed->load()) {
            update.phase = m_drained.load() ? Phase::Closed : Phase::Closing;
            update.question.reset();
        }
        m_latest = std::move(update);
        notify = !std::exchange(m_notice_pending, true);
    }
    if (notify) m_notify();
}

std::optional<Update> Session::take()
{
    std::lock_guard lock{m_mutex};
    m_notice_pending = false;
    return std::exchange(m_latest, {});
}

void Session::acknowledgeTransactions()
{
    std::lock_guard lock{m_mutex};
    if (!m_refresh_pending && m_pending.transactions.empty() && !m_pending.rescan &&
        (!m_latest || (m_latest->transactions.empty() && !m_latest->rescan))) m_transactions_pending = false;
}
std::optional<std::vector<WalletDescriptor>> ListDescriptors(interfaces::Node& node, const std::string& wallet_name)
{
    const auto encoded = QUrl::toPercentEncoding(QString::fromStdString(wallet_name));
    UniValue response;
    try { response = node.executeRpc("listdescriptors", UniValue{UniValue::VARR}, "/wallet/" + std::string{encoded.constData(), size_t(encoded.size())}); }
    catch (...) { return std::nullopt; }
    const auto& values = response.find_value("descriptors");
    if (!values.isArray() || values.size() > 1024) return std::nullopt;
    std::vector<WalletDescriptor> result;
    for (const auto& value : values.getValues()) {
        const auto& desc = value.find_value("desc");
        if (!desc.isStr() || desc.get_str().size() > 16'384) return std::nullopt;
        WalletDescriptor item; item.descriptor = desc.get_str();
        if (const auto& active = value.find_value("active"); active.isBool()) item.active = active.get_bool();
        if (const auto& internal = value.find_value("internal"); internal.isBool()) item.internal = internal.get_bool();
        if (const auto& timestamp = value.find_value("timestamp"); timestamp.isNum()) item.timestamp = timestamp.getInt<int64_t>();
        if (const auto& range = value.find_value("range"); range.isArray() && range.size() == 2 && range[0].isNum() && range[1].isNum())
            item.range = std::pair{range[0].getInt<int64_t>(), range[1].getInt<int64_t>()};
        if (const auto& next = value.find_value("next_index"); next.isNum()) item.next_index = next.getInt<int64_t>();
        result.push_back(std::move(item));
    }
    return result;
}

std::vector<std::string> ActiveOutputTypes(const std::vector<WalletDescriptor>& descriptors, bool internal)
{
    std::vector<std::string> types;
    for (const OutputType type : {OutputType::BECH32M, OutputType::BECH32, OutputType::P2SH_SEGWIT, OutputType::LEGACY}) {
        const bool active = std::any_of(descriptors.begin(), descriptors.end(), [&](const WalletDescriptor& item) {
            if (!item.active || item.internal != internal) return false;
            FlatSigningProvider provider; std::string error;
            const auto parsed = Parse(item.descriptor, provider, error, /*require_checksum=*/false);
            return parsed.size() == 1 && parsed.front()->GetOutputType() == type;
        });
        if (active) types.push_back(FormatOutputType(type));
    }
    return types;
}

std::string ChangeTypeFallback(const std::vector<std::string>& change_types, bool change_type_configured)
{
    // Core uses Taproot or SegWit change when the wallet has it, else the
    // default address type, which a nested SegWit or legacy wallet lacks.
    const auto has = [&](const char* type) { return std::find(change_types.begin(), change_types.end(), type) != change_types.end(); };
    if (change_type_configured || change_types.empty() || has("bech32m") || has("bech32")) return {};
    return change_types.front();
}

Session::Preferences ChainPreferences(interfaces::Chain& chain)
{
    return {
        [&chain](const std::string& name) {
            const std::lock_guard lock{QmlCoreSettings::SettingsWriterMutex()};
            const auto values = chain.getRwSetting("qml_receive_address_types");
            const auto& value = values[name];
            return value.isStr() ? value.get_str() : std::string{};
        },
        [&chain](const std::string& name, const std::string& type) {
            const std::lock_guard lock{QmlCoreSettings::SettingsWriterMutex()};
            return chain.updateRwSetting("qml_receive_address_types", [&](common::SettingsValue& values) {
                if (!values.isObject()) values = common::SettingsValue{UniValue::VOBJ};
                values.pushKV(name, type);
                return interfaces::SettingsAction::WRITE;
            });
        }};
}
} // namespace walletopening

namespace walletopening {
namespace {
struct SingleKeyDescriptor {
    QString descriptor, script, origin, fingerprint, derivation_path, xpub, branch, closing, checksum;
};

// Matches a normalized single-key descriptor such as wpkh([fp/84h/0h/0h]xpub/0/*).
std::optional<SingleKeyDescriptor> ParseSingleKey(const std::string& descriptor)
{
    static const QRegularExpression single_key_descriptor{QStringLiteral(
        "^((?:pkh|wpkh|sh\\(wpkh|tr)\\()"
        "(\\[([0-9a-f]{8})((?:/[0-9]+[h']?)*)\\])?"
        "([xt]pub[1-9A-HJ-NP-Za-km-z]+)((?:/[0-9]+)*)/\\*(\\)+)(?:#([0-9a-z]{8}))?$")};
    const QRegularExpressionMatch match{single_key_descriptor.match(QString::fromStdString(descriptor))};
    if (!match.hasMatch()) return std::nullopt;
    return SingleKeyDescriptor{
        .descriptor = match.captured(0),
        .script = match.captured(1),
        .origin = match.captured(2),
        .fingerprint = match.captured(3),
        .derivation_path = match.captured(2).isEmpty() ? QString{} : QStringLiteral("m") + match.captured(4),
        .xpub = match.captured(5),
        .branch = match.captured(6),
        .closing = match.captured(7),
        .checksum = match.captured(8),
    };
}

struct WatchOnlyText {
    QString text;
    // Empty when receive and change could not be joined and are listed separately.
    QVariantMap parts;
};

// Joins the receive and change chains into one BIP 389 multipath descriptor.
WatchOnlyText Join(const SingleKeyDescriptor& receive, const std::optional<SingleKeyDescriptor>& change)
{
    QString path{receive.branch + QStringLiteral("/*")};
    QString checksum{receive.checksum};
    QString text{receive.descriptor};
    if (change) {
        static const QRegularExpression single_step{QStringLiteral("^/[0-9]+$")};
        if (change->script != receive.script || change->origin != receive.origin || change->xpub != receive.xpub ||
            !single_step.match(receive.branch).hasMatch() || !single_step.match(change->branch).hasMatch()) {
            return {.text = receive.descriptor + QLatin1Char('\n') + change->descriptor, .parts = {}};
        }
        path = QStringLiteral("/<%1;%2>/*").arg(receive.branch.mid(1), change->branch.mid(1));
        const std::string descriptor{QString{receive.script + receive.origin + receive.xpub + path + receive.closing}.toStdString()};
        checksum = QString::fromStdString(GetDescriptorChecksum(descriptor));
        text = QString::fromStdString(descriptor) + QLatin1Char('#') + checksum;
    }
    QVariantMap parts;
    parts.insert(QStringLiteral("opening"), receive.script);
    parts.insert(QStringLiteral("origin"), receive.origin);
    parts.insert(QStringLiteral("key"), receive.xpub);
    parts.insert(QStringLiteral("path"), path);
    parts.insert(QStringLiteral("closing"), receive.closing);
    parts.insert(QStringLiteral("checksum"), checksum);
    return {.text = text, .parts = parts};
}

constexpr std::array EXPORT_TYPES{OutputType::BECH32M, OutputType::BECH32, OutputType::P2SH_SEGWIT, OutputType::LEGACY};

std::optional<OutputType> ScriptType(const QString& script)
{
    if (script == QLatin1String("tr(")) return OutputType::BECH32M;
    if (script == QLatin1String("wpkh(")) return OutputType::BECH32;
    if (script == QLatin1String("sh(wpkh(")) return OutputType::P2SH_SEGWIT;
    if (script == QLatin1String("pkh(")) return OutputType::LEGACY;
    return std::nullopt;
}

QString ScriptName(OutputType type)
{
    switch (type) {
    case OutputType::BECH32M: return QStringLiteral("tr");
    case OutputType::BECH32: return QStringLiteral("wpkh");
    case OutputType::P2SH_SEGWIT: return QStringLiteral("sh(wpkh)");
    case OutputType::LEGACY: return QStringLiteral("pkh");
    case OutputType::UNKNOWN: return {};
    }
    return {};
}

// SLIP-132 prefixes (ypub, zpub, ...) tell xpub-only wallets which script type to derive.
QString Slip132ExtendedKey(const QString& xpub, OutputType type)
{
    using Version = std::array<unsigned char, 4>;
    static constexpr Version MAINNET_XPUB{0x04, 0x88, 0xb2, 0x1e};
    Version mainnet, testnet;
    switch (type) {
    case OutputType::P2SH_SEGWIT: mainnet = {0x04, 0x9d, 0x7c, 0xb2}; testnet = {0x04, 0x4a, 0x52, 0x62}; break;
    case OutputType::BECH32: mainnet = {0x04, 0xb2, 0x47, 0x46}; testnet = {0x04, 0x5f, 0x1c, 0xf6}; break;
    default: return xpub;
    }
    std::vector<unsigned char> data;
    if (!DecodeBase58Check(xpub.toStdString(), data, BIP32_EXTKEY_WITH_VERSION_SIZE) || data.size() != BIP32_EXTKEY_WITH_VERSION_SIZE) return {};
    const Version& version{std::equal(MAINNET_XPUB.begin(), MAINNET_XPUB.end(), data.begin()) ? mainnet : testnet};
    std::copy(version.begin(), version.end(), data.begin());
    return QString::fromStdString(EncodeBase58Check(data));
}

QString TypeId(OutputType type) { return QString::fromStdString(FormatOutputType(type)); }

enum class PublicImport { Importable, NeedsPrivateKeys, NoScripts };
PublicImport ClassifyPublicImport(const std::string& descriptor)
{
    FlatSigningProvider keys;
    std::string error;
    const auto parsed{Parse(descriptor, keys, error, /*require_checksum=*/false)};
    if (parsed.empty()) return PublicImport::NeedsPrivateKeys;
    // unused(), as addhdkey adds, has no addresses, and a wallet without
    // private keys rejects it.
    if (std::ranges::any_of(parsed, [](const auto& desc) { return !desc->HasScripts(); })) return PublicImport::NoScripts;
    // Hardened derivation after the key, as in a migrated wallet's old HD chain,
    // needs the private key, so importdescriptors rejects the public form.
    const bool expands{std::ranges::all_of(parsed, [&](const auto& desc) {
        std::vector<CScript> scripts;
        FlatSigningProvider out;
        return desc->Expand(0, keys, scripts, out);
    })};
    return expands ? PublicImport::Importable : PublicImport::NeedsPrivateKeys;
}

const WalletDescriptor* Active(const std::vector<WalletDescriptor>& descriptors, OutputType type, bool internal)
{
    for (const auto& item : descriptors) {
        if (!item.active || item.internal != internal) continue;
        FlatSigningProvider provider; std::string error;
        const auto parsed = Parse(item.descriptor, provider, error, /*require_checksum=*/false);
        if (parsed.size() == 1 && parsed.front()->GetOutputType() == type) return &item;
    }
    return nullptr;
}
} // namespace

backup::DescriptorExports DescribeDescriptors(const std::vector<WalletDescriptor>& descriptors)
{
    backup::DescriptorExports result;
    for (const OutputType type : EXPORT_TYPES) {
        const auto* receive_item = Active(descriptors, type, /*internal=*/false);
        const auto receive = receive_item ? ParseSingleKey(receive_item->descriptor) : std::nullopt;
        if (!receive) continue;
        const auto* change_item = Active(descriptors, type, /*internal=*/true);
        const auto change = change_item ? ParseSingleKey(change_item->descriptor) : std::nullopt;
        // A change chain in another form is listed as it is, and no single key covers it.
        const bool change_unreadable{change_item && !change};
        QVariantMap item;
        item.insert(QStringLiteral("id"), TypeId(type));
        item.insert(QStringLiteral("label"), QmlUtil::OutputTypeLabel(type));
        WatchOnlyText descriptor{Join(*receive, change)};
        if (change_unreadable) descriptor = {.text = receive->descriptor + QLatin1Char('\n') + QString::fromStdString(change_item->descriptor), .parts = {}};
        item.insert(QStringLiteral("scriptName"), ScriptName(type));
        item.insert(QStringLiteral("descriptor"), descriptor.text);
        item.insert(QStringLiteral("descriptorParts"), descriptor.parts);
        item.insert(QStringLiteral("receiveChain"), receive->branch.mid(1));
        item.insert(QStringLiteral("changeChain"), change ? change->branch.mid(1) : QString{});
        item.insert(QStringLiteral("coversChange"), change.has_value() || descriptor.text.contains(QLatin1Char('\n')));
        item.insert(QStringLiteral("xpub"), receive->xpub);
        // A bare key implies /0/* and /1/*, so any other layout needs the descriptor.
        const bool key_covers_both{!change_unreadable && receive->branch == QLatin1String("/0") &&
                                   change && !descriptor.parts.isEmpty() && change->branch == QLatin1String("/1")};
        item.insert(QStringLiteral("extendedKey"), key_covers_both ? Slip132ExtendedKey(receive->xpub, type) : QString{});
        item.insert(QStringLiteral("fingerprint"), receive->fingerprint);
        item.insert(QStringLiteral("derivationPath"), receive->derivation_path);
        result.active.append(item);
    }

    // Descriptors that no longer give out addresses but may still hold funds.
    struct Inactive { SingleKeyDescriptor descriptor; OutputType type; bool used; };
    std::vector<Inactive> found;
    for (const auto& item : descriptors) {
        if (item.active) continue;
        const auto descriptor = ParseSingleKey(item.descriptor);
        const auto type = descriptor ? ScriptType(descriptor->script) : std::nullopt;
        if (!type) continue;
        // next_index only moves once an address is handed out or seen in a transaction.
        found.push_back({*descriptor, *type, item.next_index.value_or(0) > 0});
    }
    std::ranges::sort(found, {}, [](const Inactive& item) {
        return std::tuple{std::ranges::find(EXPORT_TYPES, item.type) - EXPORT_TYPES.begin(),
                          item.descriptor.origin, item.descriptor.xpub, item.descriptor.branch};
    });
    const auto append = [&](const Inactive& receive, const std::optional<SingleKeyDescriptor>& change) {
        QVariantMap item;
        item.insert(QStringLiteral("id"), TypeId(receive.type));
        item.insert(QStringLiteral("label"), QmlUtil::OutputTypeLabel(receive.type));
        item.insert(QStringLiteral("scriptName"), ScriptName(receive.type));
        item.insert(QStringLiteral("descriptor"), Join(receive.descriptor, change).text);
        item.insert(QStringLiteral("coversChange"), change.has_value());
        item.insert(QStringLiteral("xpub"), receive.descriptor.xpub);
        item.insert(QStringLiteral("fingerprint"), receive.descriptor.fingerprint);
        result.inactive.append(item);
    };
    for (auto it = found.begin(); it != found.end();) {
        const auto end = std::find_if(it, found.end(), [&](const Inactive& item) {
            return item.type != it->type || item.descriptor.origin != it->descriptor.origin || item.descriptor.xpub != it->descriptor.xpub;
        });
        if (std::any_of(it, end, [](const Inactive& item) { return item.used; })) {
            if (end - it == 2) append(*it, std::next(it)->descriptor);
            else std::for_each(it, end, [&](const Inactive& item) { append(item, std::nullopt); });
        }
        it = end;
    }

    // Every descriptor in the same form as listdescriptors, ready for importdescriptors.
    std::vector<const WalletDescriptor*> importable;
    for (const auto& item : descriptors) {
        switch (ClassifyPublicImport(item.descriptor)) {
        case PublicImport::Importable: importable.push_back(&item); break;
        case PublicImport::NeedsPrivateKeys: ++result.omitted; break;
        case PublicImport::NoScripts: break;
        }
    }
    std::ranges::sort(importable, {}, &WalletDescriptor::descriptor);
    if (!importable.empty()) {
        UniValue list{UniValue::VARR};
        for (const auto* info : importable) {
            UniValue item{UniValue::VOBJ};
            item.pushKV("desc", info->descriptor);
            // The import rescans from here, so "now" would miss older transactions.
            item.pushKV("timestamp", info->timestamp);
            item.pushKV("active", info->active);
            if (info->active) item.pushKV("internal", info->internal);
            if (info->range) {
                UniValue range{UniValue::VARR};
                range.push_back(info->range->first);
                // A used-up range ends before next_index, which importdescriptors rejects.
                const int64_t next{info->next_index.value_or(0)};
                range.push_back(std::max(info->range->second, next));
                item.pushKV("range", std::move(range));
                item.pushKV("next_index", next);
            }
            list.push_back(std::move(item));
        }
        result.import_json = QString::fromStdString(list.write(2));
    }
    result.known = true;
    return result;
}
} // namespace walletopening
