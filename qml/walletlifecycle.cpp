// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/walletlifecycle.h>
#include <qml/walletloading.h>
#include <qml/retainedvalue.h>

#include <QScopeGuard>

#include <algorithm>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace {
std::string TrimTarget(std::string_view value)
{
    const auto first = value.find_first_not_of(" \f\n\r\t\v");
    if (first == std::string_view::npos) return {};
    const auto last = value.find_last_not_of(" \f\n\r\t\v");
    return std::string{value.substr(first, last - first + 1)};
}
} // namespace

namespace walletlifecycle {
LoadSubscription::LoadSubscription(execution::Executor* executor, Register registration, Capture capture, Notify notify,
                                   std::function<uint64_t()> incoming_stamp, std::function<std::string(interfaces::Wallet&)> read_name)
    : m_core(executor ? std::make_shared<execution::SerialQueue>(executor->makeNodeStrand()) : nullptr),
      m_utility(executor ? std::make_shared<execution::SerialQueue>(executor->makeUtilityStrand()) : nullptr),
      m_outcomes(executor ? std::make_shared<execution::ValueCleanupQueue>(
          std::make_shared<execution::SerialQueue>(executor->makeControlStrand())) : nullptr),
      m_cleanups(m_utility ? std::make_shared<execution::ValueCleanupQueue>(m_utility) : nullptr),
      m_registration(std::move(registration)), m_capture(std::move(capture)), m_notify(std::move(notify)),
      m_incoming_stamp(std::move(incoming_stamp)),
      m_read_name(read_name ? std::move(read_name) : [](interfaces::Wallet& wallet) { return wallet.getWalletName(); })
{
    if (!m_core || !m_registration || !m_capture || !m_notify) throw std::invalid_argument("Missing wallet lifecycle port");
    auto owner = std::make_shared<std::shared_ptr<LoadSubscription>>();
    auto failed = std::make_shared<bool>(false);
    auto finish = m_cleanups->hold([owner, failed] {
        if (*owner) (*owner)->cleanupFinished(*failed);
    });
    if (!finish) throw std::invalid_argument("Wallet lifecycle queue is closed");
    auto cleanup = m_cleanups->hold([owner, failed, finish = std::move(finish)]() mutable {
        if (*owner) *failed = (*owner)->cleanup();
        // Releasing the notification context queues its cleanup before completion.
        finish.reset();
        if (*owner) (*owner)->m_utility->close();
    });
    if (!cleanup) throw std::invalid_argument("Wallet lifecycle queue is closed");
    m_cleanup_on_utility = [owner, cleanup = std::move(cleanup)](auto self) mutable {
        *owner = std::move(self);
        cleanup.reset();
    };
}

std::shared_ptr<LoadSubscription::UnloadEvent> LoadSubscription::subscribeUnload(interfaces::Wallet& wallet, bool allow_defer)
{
    // Observe unload before posting the wallet to the GUI.
    auto unload_event = std::make_shared<UnloadEvent>();
    std::weak_ptr<walletloading::DeferredUnload> weak_deferred;
    if (allow_defer) {
        auto deferred_unload = std::make_shared<walletloading::DeferredUnload>();
        unload_event->deferred_unload = deferred_unload;
        weak_deferred = deferred_unload;
    }
    unload_event->handler = wallet.handleUnload([unloaded = unload_event->unloaded, stamp = m_incoming_stamp,
                                                 deferred_unload = std::move(weak_deferred)] {
        uint64_t sequence{1};
        try { if (stamp) sequence = stamp(); } catch (...) { sequence = 0; }
        uint64_t empty{0};
        unloaded->compare_exchange_strong(empty, sequence ? sequence : std::numeric_limits<uint64_t>::max());
        if (const auto slot = deferred_unload.lock()) slot->disconnectIfDeferred();
    });
    if (!unload_event->handler) throw std::runtime_error("Wallet unload notification producer unavailable");
    return unload_event;
}

std::vector<LoadSubscription::Entry> LoadSubscription::captureEntries(std::vector<std::unique_ptr<interfaces::Wallet>> wallets)
{
    std::vector<Entry> entries;
    entries.reserve(wallets.size());
    for (auto& wallet : wallets) {
        if (!wallet) throw std::runtime_error("Invalid wallet snapshot");
        Entry entry;
        entry.initial_wallet = std::move(wallet);
        entry.unload_event = subscribeUnload(*entry.initial_wallet, /*allow_defer=*/false);
        entry.name = m_read_name(*entry.initial_wallet);
        entries.push_back(std::move(entry));
    }
    return entries;
}

execution::SubmitResult LoadSubscription::start()
{
    {
        std::lock_guard lock{m_mutex};
        if (m_stopping) return {{}, execution::Rejection::Closed};
        if (m_started) return {{}, execution::Rejection::Invalid};
        m_started = true;
    }
    if (postCore(&LoadSubscription::registerWallets, &LoadSubscription::registered)) return {};
    if (m_stopping) return {{}, execution::Rejection::Closed};
    requestFailure(FailureReason::Backend);
    return {{}, execution::Rejection::Transport};
}

void LoadSubscription::registerWallets()
{
    if (m_stopping) return;
    auto handler = m_registration([weak = weak_from_this()](std::unique_ptr<interfaces::Wallet> wallet) {
        if (const auto owner = weak.lock()) owner->onWalletLoaded(std::move(wallet));
    });
    if (!handler) throw std::runtime_error("Wallet notification producer unavailable");
    {
        std::lock_guard lock{m_mutex};
        m_handler = std::move(handler);
    }
    if (m_stopping) return;
    auto entries = captureEntries(m_capture());
    std::deque<Entry> initial{std::make_move_iterator(entries.begin()), std::make_move_iterator(entries.end())};
    std::lock_guard lock{m_mutex};
    m_initial.swap(initial);
}

struct LoadSubscription::ActiveWork {
    std::shared_ptr<LoadSubscription> owner;
    ~ActiveWork() { if (owner) owner->endWork(); }
};

std::shared_ptr<LoadSubscription::ActiveWork> LoadSubscription::beginWork()
{
    auto work = std::make_shared<ActiveWork>();
    std::lock_guard lock{m_mutex};
    if (m_stopping) return {};
    ++m_active_work;
    work->owner = shared_from_this();
    return work;
}

void LoadSubscription::endWork()
{
    {
        std::lock_guard lock{m_mutex};
        --m_active_work;
    }
    scheduleCleanup();
}

bool LoadSubscription::postCore(void (LoadSubscription::*work)(), void (LoadSubscription::*done)())
{
    // Claim the live subscription when the turn starts. A queued scan must
    // never delay disposal of notifications that Core itself is waiting for.
    auto active = std::make_shared<std::shared_ptr<ActiveWork>>();
    auto task = execution::MakeTask([weak = weak_from_this(), active, work] {
        if (auto self = weak.lock()) {
            *active = self->beginWork();
            if (*active) ((*self).*work)();
        }
    }, [active, done] {
        if (*active) ((*(*active)->owner).*done)();
    }, [active](std::exception_ptr) {
        if (*active) (*active)->owner->failed();
    });
    return bool(m_outcomes->postWithOutcome(*m_core, std::move(task)));
}

void LoadSubscription::scheduleCleanup()
{
    decltype(m_cleanup_on_utility) dispose;
    {
        std::lock_guard lock{m_mutex};
        if (!m_stopping || m_active_work) return;
        dispose = std::move(m_cleanup_on_utility);
    }
    if (dispose) dispose(shared_from_this());
}

void LoadSubscription::cleanupFinished(bool cleanup_failed)
{
    auto reason = m_failure.load();
    if (m_failed) {
        if (reason == FailureReason::None) reason = FailureReason::Backend;
        if (const auto update = m_state.apply(Event::RegistrationFailed)) m_notify({*update, false, reason});
    }
    m_state.apply(Event::Close);
    if (const auto update = m_state.apply(Event::CleanupFinished)) m_notify({*update, cleanup_failed, reason});
}

void LoadSubscription::registered()
{
    if (m_stopping) {
        m_state.apply(Event::Close);
        return;
    }
    if (const auto update = m_state.apply(Event::Registered)) {
        {
            std::lock_guard lock{m_mutex};
            m_initial_ready = true;
        }
        m_notify({*update, false});
    }
}

void LoadSubscription::failed()
{
    if (m_stopping) return;
    m_failed = true;
    auto reason = FailureReason::None;
    m_failure.compare_exchange_strong(reason, FailureReason::Backend);
    if (const auto update = m_state.apply(Event::RegistrationFailed)) m_notify({*update, false, m_failure.load()});
    dispose();
}

void LoadSubscription::publishChanged()
{
    const auto update = m_state.apply(Event::Notification);
    if (!update) return;
    {
        std::lock_guard lock{m_mutex};
        if (std::exchange(m_change_update_pending, true)) return;
    }
    m_notify({*update, false});
}

void LoadSubscription::onWalletLoaded(std::unique_ptr<interfaces::Wallet> wallet)
{
    if (m_stopping) return;
    std::shared_ptr<ActiveWork> active;
    try { active = beginWork(); }
    catch (...) { requestFailure(FailureReason::QueueFull); return; }
    if (!active) return;
    uint64_t delivery{0};
    bool queued{false};
    const auto release_delivery = qScopeGuard([&] {
        if (delivery && !queued) { std::lock_guard lock{m_mutex}; m_unpublished.erase(delivery); }
    });
    // The wallet must die before the callback releases its work.
    auto incoming = std::move(wallet);
    std::shared_ptr<const NotificationContext> context;
    try {
        std::lock_guard lock{m_mutex};
        if (m_stopping || m_failed) return;
        if (m_notification_sequence != std::numeric_limits<uint64_t>::max()) {
            delivery = m_notification_sequence + 1;
            m_unpublished.insert(delivery);
            m_notification_sequence = delivery;
            context = m_notification_context;
        }
    } catch (...) { requestFailure(FailureReason::QueueFull); return; }
    if (!delivery) { requestFailure(FailureReason::QueueFull); return; }
    uint64_t stamp{0};
    if (m_incoming_stamp) {
        try { stamp = m_incoming_stamp(); } catch (...) { requestFailure(FailureReason::Backend); return; }
        if (!stamp) { requestFailure(FailureReason::QueueFull); return; }
    }
    if (!incoming) { requestFailure(FailureReason::Backend); return; }
    try {
        auto unload_event = subscribeUnload(*incoming, /*allow_defer=*/true);
        const auto capture = context ? context->creation_watch : nullptr;
        auto handle = std::make_shared<walletloading::ObservedLoad>(
            std::move(incoming), std::move(unload_event->handler), unload_event->unloaded, bool(capture),
            std::move(unload_event->deferred_unload));
        if (capture && !capture->capture(handle, stamp)) { requestFailure(FailureReason::QueueFull); return; }
        std::lock_guard lock{m_mutex};
        if (m_stopping || m_failed) return;
        m_pending.push_back({std::move(handle), std::move(context), stamp, delivery}); queued = true;
    } catch (...) { requestFailure(FailureReason::QueueFull); return; }
    requestScan();
}

void LoadSubscription::requestFailure(FailureReason reason)
{
    { std::lock_guard lock{m_mutex}; if (m_notification_context && m_notification_context->creation_watch) m_notification_context->creation_watch->fail(); }
    auto previous = FailureReason::None;
    m_failure.compare_exchange_strong(previous, reason);
    if (m_failed.exchange(true)) return;
    const auto self = shared_from_this();
    if (!m_utility->post([self] { self->failed(); })) dispose();
}

void LoadSubscription::requestScan()
{
    {
        std::lock_guard lock{m_mutex};
        if (m_stopping || m_failed || m_scan_pending.exchange(true)) return;
    }
    if (!postCore(&LoadSubscription::scan, &LoadSubscription::scanFinished) && !m_stopping) {
        requestFailure(FailureReason::Backend);
    }
}

void LoadSubscription::scanFinished()
{
    {
        std::lock_guard lock{m_mutex};
        m_scan_pending = false;
    }
    if (m_stopping || m_failed) return;
    publishChanged();
    bool more;
    {
        std::lock_guard lock{m_mutex};
        more = !m_pending.empty();
    }
    if (more) requestScan();
}

void LoadSubscription::scan()
{
    std::vector<Pending> pending;
    {
        std::lock_guard lock{m_mutex};
        pending.swap(m_pending);
    }
    if (m_stopping) return;
    std::vector<Entry> entries;
    entries.reserve(pending.size());
    for (auto& notification : pending) {
        auto name = notification.wallet->describe(m_read_name).name;
        const auto& context = notification.context;
        if (context && !context->deferred_name.empty() && name == context->deferred_name) {
            notification.wallet->defer();
            std::lock_guard lock{m_mutex};
            m_unpublished.erase(notification.notification_sequence);
            continue;
        }
        std::shared_ptr<void> origin;
        if (context) {
            if (context->creation_origin && !context->creation_target.empty() && name == context->creation_target) {
                origin = context->creation_origin;
            } else if (context->command_origin && !context->command_target.empty() && name == context->command_target) {
                origin = context->command_origin;
            } else if (context->creation_origin && context->creation_target.empty()) {
                origin = context->creation_origin;
            } else if (context->command_origin && context->command_target.empty()) {
                origin = context->command_origin;
            } else {
                origin = context->open_origin;
            }
        }
        entries.push_back({std::move(name), std::move(notification.wallet), context ? context->select_wallet : true,
            context ? context->selection_revision : 0, std::move(origin), notification.incoming_sequence,
            notification.notification_sequence, notification.notification_sequence, {}, {}});
    }
    std::vector<Entry> disposed;
    disposed.reserve(entries.size());
    {
        std::lock_guard lock{m_mutex};
        for (auto& entry : entries) {
            const auto slot = m_ready.try_emplace(entry.name).first;
            if (slot->second.wallet) {
                // Transfer the older status check's unsettled dependency to
                // its replacement; a bounded result cannot overtake this slot.
                const auto first = std::min(slot->second.settlement_sequence, entry.settlement_sequence);
                const auto last = std::max(slot->second.settlement_sequence, entry.settlement_sequence);
                m_unpublished.erase(last);
                slot->second.settlement_sequence = first;
                entry.settlement_sequence = first;
            }
            if (slot->second.wallet && slot->second.incoming_sequence > entry.incoming_sequence) {
                disposed.push_back(std::move(entry));
                continue;
            }
            disposed.push_back(std::move(slot->second));
            slot->second = std::move(entry);
        }
    }
    // Replaced backend handles die outside the shared state mutex, on Core.
}

bool LoadSubscription::setNotificationContext(NotificationContext next)
{
    if (m_stopping || m_failed) return false;
    next.deferred_name = TrimTarget(next.deferred_name);
    next.creation_target = TrimTarget(next.creation_target);
    next.command_target = TrimTarget(next.command_target);
    std::shared_ptr<ActiveWork> active;
    std::shared_ptr<NotificationContext> context;
    const auto make = [&] {
        return std::make_unique<NotificationContext>(std::move(next));
    };
    try {
        active = beginWork();
        if (!active) return false;
        context = execution::RetainValues<NotificationContext>(
            [this](auto cleanup) { return m_cleanups->hold(std::move(cleanup)); }, make);
    } catch (...) { requestFailure(FailureReason::QueueFull); return false; }
    if (!context) { requestFailure(FailureReason::QueueFull); return false; }
    std::shared_ptr<const NotificationContext> published = std::move(context);
    { std::lock_guard lock{m_mutex}; if (m_stopping || m_failed) return false; m_notification_context.swap(published); }
    // The replaced context closes on a worker even without a pending incoming.
    return true;
}

void LoadSubscription::rejectNotificationContext()
{
    requestFailure(FailureReason::QueueFull);
}

void LoadSubscription::dispose()
{
    {
        std::lock_guard lock{m_mutex};
        if (m_stopping.exchange(true)) return;
    }
    m_core->close();
    scheduleCleanup();
}

void LoadSubscription::whenClosed(std::function<void()> done)
{
    m_utility->whenDrained(std::move(done));
}

bool LoadSubscription::cleanup()
{
    m_stopping = true;
    // All running callbacks, outcomes and claimed transfers have released.
    bool cleanup_failed{false};
    std::unique_ptr<interfaces::Handler> handler;
    { std::lock_guard lock{m_mutex}; handler = std::move(m_handler); }
    if (handler) {
        try { handler->disconnect(); }
        catch (...) { cleanup_failed = true; }
        handler.reset();
    }
    std::vector<Pending> pending;
    std::deque<Entry> initial;
    std::map<std::string, Entry> ready;
    std::set<uint64_t> unpublished;
    std::shared_ptr<const NotificationContext> context;
    {
        std::lock_guard lock{m_mutex};
        context=std::move(m_notification_context);
        pending.swap(m_pending);
        initial.swap(m_initial);
        ready.swap(m_ready);
        unpublished.swap(m_unpublished);
    }
    return cleanup_failed;
}

uint64_t LoadSubscription::notificationSequence() const
{
    std::lock_guard lock{m_mutex};
    return m_notification_sequence;
}
LoadSubscription::Settlement LoadSubscription::settlementThrough(uint64_t cutoff_guard) const
{
    std::lock_guard lock{m_mutex};
    if (m_stopping || m_failed) return Settlement::Unavailable;
    return !m_unpublished.empty() && *m_unpublished.begin() <= cutoff_guard ? Settlement::Pending : Settlement::Settled;
}

std::unique_ptr<LoadSubscription::PendingLoad> LoadSubscription::take(bool initial)
{
    if (!initial) acknowledgeChange();
    auto active = beginWork();
    if (!active) return {};

    auto result = std::unique_ptr<PendingLoad>{new PendingLoad};
    std::lock_guard lock{m_mutex};
    if (m_stopping || m_failed || !m_initial_ready || m_transfer_disposal_pending) return {};
    if (initial ? m_initial.empty() : m_ready.empty()) return result;
    result->entries.reserve(GUI_TRANSFER);
    result->m_cleanup = std::make_shared<std::vector<Entry>>();
    result->m_dispose = m_cleanups->hold([active, entries = result->m_cleanup, initial] {
        entries->clear();
        active->owner->transferDisposed(initial);
    });
    if (!result->m_dispose) return {};
    m_transfer_disposal_pending = true;

    while (result->entries.size() < GUI_TRANSFER) {
        if (initial) {
            if (m_initial.empty()) break;
            result->entries.push_back(std::move(m_initial.front()));
            m_initial.pop_front();
        } else {
            if (m_ready.empty()) break;
            auto node = m_ready.extract(m_ready.begin());
            const auto delivery = node.mapped().settlement_sequence;
            result->entries.push_back(std::move(node.mapped()));
            m_unpublished.erase(delivery);
        }
    }
    return result;
}

void LoadSubscription::acknowledgeChange()
{
    // Delivery can occur during a nested GUI event loop while the previous
    // transfer is still active. Acknowledge the wakeup even if data cannot yet
    // be claimed, so background disposal can publish the next continuation.
    std::lock_guard lock{m_mutex};
    m_change_update_pending = false;
}

std::unique_ptr<LoadSubscription::PendingLoad> LoadSubscription::takeInitial() { return take(true); }
std::unique_ptr<LoadSubscription::PendingLoad> LoadSubscription::takeNotifications() { return take(false); }
LoadSubscription::PendingLoad::~PendingLoad()
{
    if (m_dispose) *m_cleanup = std::move(entries);
}

void LoadSubscription::transferDisposed(bool initial)
{
    { std::lock_guard lock{m_mutex}; m_transfer_disposal_pending = false; }
    if (m_stopping) return;
    if (initial) m_notify({UpdateKind::InitialLoad, false});
    else publishChanged();
}
} // namespace walletlifecycle
