// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_WALLETOPENING_H
#define BITCOIN_QML_WALLETOPENING_H

#include <qml/changecounter.h>

#include <qml/execution.h>
#include <qml/walletopeningstate.h>
#include <qml/walletsigning.h>

#include <interfaces/handler.h>
#include <interfaces/wallet.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

namespace interfaces { class Chain; }
namespace execution { class SerialQueue; class ValueCleanupQueue; }

namespace walletopening {
using Source = std::variant<std::shared_ptr<interfaces::Wallet>, std::unique_ptr<interfaces::Wallet>>;
/** Order observed application callbacks, never infer a Core backend identity. */
struct NativeEventClock {
    std::atomic<uint64_t> value{0};
    uint64_t next() noexcept {
        auto previous = value.load();
        while (previous != std::numeric_limits<uint64_t>::max()) {
            if (value.compare_exchange_weak(previous, previous + 1)) return previous + 1;
        }
        return 0;
    }
};
struct NativeEvents {
    std::shared_ptr<NativeEventClock> clock;
    std::shared_ptr<std::atomic<uint64_t>> unloaded;
    void observeUnload() const noexcept {
        if (!clock || !unloaded) return;
        const auto stamp = clock->next();
        uint64_t empty{0};
        unloaded->compare_exchange_strong(empty, stamp ? stamp : std::numeric_limits<uint64_t>::max());
    }
};

class ClosedFlag {
public:
    ClosedFlag() = default;
    explicit ClosedFlag(std::shared_ptr<std::atomic_bool> gate) : m_gate(std::move(gate)) {}
    operator bool() const { return m_local || (m_gate && m_gate->load()); }
    ClosedFlag& operator=(bool closed) { m_local = closed; return *this; }
    std::shared_ptr<std::atomic_bool> shared() const { return m_gate; }
private:
    std::shared_ptr<std::atomic_bool> m_gate;
    bool m_local{false};
};
// Application policy supplied by public interface composition, read on Core.
// Wallet consumers never reach through interfaces::Wallet to CWallet/chain.
struct FeePolicy {
    std::function<CAmount()> minimum_relay;
};
struct Metadata {
    std::string name;
    bool private_keys_disabled{false}, external_signer{false};
    bool encrypted{false}, locked{false};
    bool can_get_addresses{false}, taproot{false};
    std::string receive_preference;
    // The wallet's default type when -addresstype was set explicitly, else
    // empty. Receive starts from it while no type has been chosen (#1137).
    std::string configured_receive_type;
    // Types Core reported it has no active descriptor for during this opening
    // (#1088). Learned from failed generation only: interfaces::Wallet has no
    // non-mutating per-type capability query, so untried types stay unknown.
    std::vector<std::string> unavailable_receive_types;
};
enum class BusyKind {
    None = 0,
    Encrypting,
    WaitingForSigner,
    BackingUp,
};
enum class ActionRefusal {
    None = 0,
    Busy,
    Closed,
};
struct BusyState {
    BusyKind kind{BusyKind::None};
    bool active() const noexcept { return kind != BusyKind::None; }
    bool operator==(const BusyState&) const = default;
};

struct HistoryKey {
    uint64_t transaction_revision{0};
    uint64_t address_revision{0};
    uint256 tip_hash{};
    bool operator==(const HistoryKey&) const = default;
};
struct HistorySnapshot {
    HistoryKey key;
    std::set<interfaces::WalletTx> transactions;
};

using RescanProgressFn = std::function<void(const std::string&, int)>;

// Run a rescan on a wallet that already has an interfaces::Wallet handle
// (watch-only import after createWallet, or open-wallet rescan). Polls cancel
// inside Core's ShowProgress callback on the owning strand's thread and calls
// wallet.abortRescan() directly so ChainScanner::TryReserve resetting m_abort
// cannot swallow an early cancel. Forwards ShowProgress updates when
// on_progress is provided.
template <typename Fn>
decltype(auto) RunCancelableRescan(interfaces::Wallet& wallet,
                                   const std::shared_ptr<std::atomic_bool>& cancel,
                                   Fn&& run,
                                   RescanProgressFn on_progress = {})
{
    auto progress = wallet.handleShowProgress(
        [&wallet, cancel, on_progress = std::move(on_progress)](const std::string& title, int progress_percent) {
            if (on_progress) on_progress(title, progress_percent);
            if (cancel && cancel->load()) wallet.abortRescan(); // NOLINT(wallet-session-cancel)
        });
    struct DisconnectGuard {
        std::unique_ptr<interfaces::Handler> handler;
        ~DisconnectGuard()
        {
            if (handler) {
                try { handler->disconnect(); } catch (...) {}
            }
        }
    } guard{std::move(progress)};
    return std::invoke(std::forward<Fn>(run), wallet);
}

struct Update {
    std::optional<Metadata> metadata;
    std::optional<bool> preference_saved;
    uint64_t preference_revision{0};
    uint64_t transaction_revision{0};
    std::map<Txid, ChangeType> transactions;
    bool addresses{false}, status{false}, rescan{false}, unloaded{false}, failed{false};
    Phase phase{Phase::Open};
    std::optional<ClosePrompt> question;
    std::optional<BusyState> busy;
};

class Session : public std::enable_shared_from_this<Session>
{
public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;
    using Notify = std::function<void()>; // enqueue-only retained GUI transport
    struct Preferences {
        std::function<std::string(const std::string&)> read;
        std::function<bool(const std::string&, const std::string&)> write;
    };
    struct Queues {
        std::shared_ptr<execution::SerialQueue> cleanup;
        std::function<void(Notify)> stop_work;
        std::shared_ptr<execution::SerialQueue> core;
        std::shared_ptr<execution::SerialQueue> outcomes;
        // Releases the native wallet, which can wait for Core. Defaults to cleanup.
        std::shared_ptr<execution::SerialQueue> native_cleanup{};
        // Off-wallet-lock signer strand and cancelable external-signer adapter.
        std::shared_ptr<execution::SerialQueue> signer{};
        walletsigning::ExternalSignFn external_signer{};
    };
    Session(std::shared_ptr<std::atomic_bool> closed, Notify notify, Preferences preferences, Clock clock,
            std::shared_ptr<std::atomic_bool> shutdown_gate, NativeEvents native_events, Queues queues);
    struct Start {
        execution::SubmitResult submitted;
        std::shared_ptr<interfaces::Wallet> borrower;
        explicit operator bool() const { return bool(submitted); }
    };
    Start start(const std::shared_ptr<interfaces::Wallet>& wallet);
    // Leaves both handles in place if the opening cannot take ownership.
    Start start(std::unique_ptr<interfaces::Wallet>& wallet, std::unique_ptr<interfaces::Handler>& unload_handler);
    Start start(Source& source, std::unique_ptr<interfaces::Handler>& unload_handler);
    // Close a transfer that start did not acquire, before requesting stop.
    void cleanupUnclaimed(Source& source, std::unique_ptr<interfaces::Handler>& unload_handler);
    // A counted public-interface borrower restricted to Session cleanup and tests.
    // Open-wallet models must use perform(), read(), or withWallet() on the wallet strand.
    std::shared_ptr<interfaces::Wallet> borrow() const;
    bool isOnWalletStrand() const noexcept;
    template <typename Fn>
    bool withWallet(Fn&& fn) const
    {
        assert(isOnWalletStrand());
        const auto wallet = borrow();
        if (!wallet) return false;
        std::invoke(std::forward<Fn>(fn), *wallet);
        return true;
    }
    Opening identity() const { return m_identity; }
    std::shared_ptr<execution::SerialQueue> coreQueue() const { return m_core_queue; }
    std::shared_ptr<execution::SerialQueue> utilityQueue() const { return m_outcomes; }
    std::shared_ptr<execution::SerialQueue> cleanupQueue() const { return m_cleanup_queue; }
    bool hasExternalSigner() const noexcept { return bool(m_signer_queue) && bool(m_external_signer); }
    void registerCancel(const std::shared_ptr<walletsigning::CancelToken>& token);
    void cancelActiveOperations();
    std::shared_ptr<void> beginBusy(BusyKind kind);
    BusyState busyState() const;
    bool isBusy() const { return busyState().active(); }
    BusyKind busyKind() const { return busyState().kind; }
    std::shared_ptr<const HistorySnapshot> historySnapshot(interfaces::Wallet& wallet);
    void observeTipHash(const uint256& tip_hash);
    void invalidateHistorySnapshot();
    std::function<execution::SubmitResult(std::shared_ptr<execution::Task>)> statusPost(
        execution::Queue queue_kind = execution::Queue::Core);
    std::shared_ptr<std::atomic_bool> closedFlag() const { return m_closed; }
    bool updatesOpen() const { return !m_closed->load() && (!m_shutdown_gate || !m_shutdown_gate->load()) && (!m_native_events.unloaded || !m_native_events.unloaded->load()); }
    bool available() const { return !m_actions_closed.load() && updatesOpen(); }
    // Stop admitting new actions and reads without cancelling in-flight
    // operations; callers invoke cancelActiveOperations() explicitly on forced
    // quit. Busy state remains readable until active operations finish.
    void close();
    class Action {
    public:
        ~Action();
        Action(const Action&) = delete;
        Action& operator=(const Action&) = delete;
        Opening identity() const { return m_identity; }
    private:
        friend class Session;
        explicit Action(Opening identity) : m_identity(std::move(identity)) {}
        const Opening m_identity;
        std::shared_ptr<Session> m_owner;
    };
    using ActionToken = std::shared_ptr<const Action>;
    struct ActionAttempt {
        ActionToken token;
        ActionRefusal refusal{ActionRefusal::None};
        BusyKind busy_kind{BusyKind::None};
        explicit operator bool() const { return bool(token); }
    };
    // App-side start/lifetime only, not a Core/RPC authorization hold.
    ActionAttempt tryStartAction();
    std::shared_ptr<const Action> startAction();
    bool runExternalSign(const std::shared_ptr<const Action>& action,
                         std::shared_ptr<PartiallySignedTransaction> unsigned_psbt,
                         std::shared_ptr<walletsigning::CancelToken> cancel,
                         std::function<void(walletsigning::ExternalSignResult, bool)> on_complete,
                         std::function<void()> on_delivery_failed = {});
    void requestClose();
    void refreshMetadata() { enqueueEvent(4); }
    void retryNotifications() { scheduleRefresh(); }
    execution::SubmitResult postOutcome(std::function<void()> work, execution::WorkClass kind = execution::WorkClass::Read);
    execution::SubmitResult postOutcomeTask(std::shared_ptr<execution::Task> packet, execution::WorkClass kind);
    // Value work with a completion reports its outcome once accepted.
    template <typename Work, typename Done>
    execution::SubmitResult postOutcome(Work work, Done done, std::function<void(std::exception_ptr)> failed,
                                        execution::WorkClass kind = execution::WorkClass::Read)
    {
        return postOutcomeTask(execution::MakeTask(std::move(work), std::move(done), std::move(failed)), kind);
    }
    // Value teardown runs on Utility and needs no GUI delivery.
    execution::SubmitResult cleanupValues(std::function<void()> work);
    // Reserve value teardown before retaining a shared input. The returned
    // hold gates cleanup through rejection/closure, without a GUI completion.
    std::shared_ptr<void> holdValues(std::function<void()> cleanup);
    uint64_t transactionRevision() const;
    // Captured atomic details only: no Session/Wallet lifetime or GUI Core read.
    std::function<bool()> statusGuard() const;
    execution::SubmitResult planAction(const std::shared_ptr<const Action>& action,
                                    std::function<void()> work);
    using Transactions = std::function<void(uint64_t, std::map<Txid, ChangeType>, bool)>;
    // Install the opening's backend result consumer, not a GUI subscription.
    // Its callback is invoked on Domain; it must retain only a weak owner.
    void onTransactions(Transactions consumer);
    execution::SubmitResult setReceivePreference(std::string type, std::shared_ptr<const Action> action = {}, std::function<void(bool)> done = {});
    // Native-only preference read; selecting a template never writes it.
    // Skips types already found unavailable in this opening.
    OutputType preferredReceiveType(interfaces::Wallet& wallet) const;
    // Record that Core has no active descriptor for this receive type.
    void markReceiveTypeUnavailable(OutputType type);
    std::vector<std::string> unavailableReceiveTypes() const;
    uint64_t preferenceRevision() const { return m_preference_revision.load(); }
    void answerClose(ClosePrompt question, bool accept);
    void dispose(bool remove_wallet = false, bool cancel_active = true);
    //! Closes the opening and acknowledges native cleanup once it finishes.
    //! The callback enqueues delivery to the caller's owning thread.
    //! When cancel_active is false (orderly shutdown), in-flight operations
    //! finish naturally unless cancelActiveOperations() is invoked explicitly.
    void stop(bool remove_wallet, Notify done, bool cancel_active = true);
    std::optional<Update> take();
    void acknowledgeTransactions();
    bool notificationsPending() const { return m_transactions_pending.load(); }

    template <typename Work, typename Done>
    execution::SubmitResult perform(const std::shared_ptr<const Action>& action, Work work, Done done,
                                 std::function<void(std::exception_ptr)> failed = {})
    {
        if (!action || action->m_identity != m_identity) return {{}, execution::Rejection::Invalid};
        auto packet = execution::MakeTask([self = shared_from_this(), action, work = std::move(work)]() mutable {
            struct Invalidate {
                Session* session;
                ~Invalidate() { session->invalidateHistorySnapshot(); }
            } invalidate{self.get()};
            return work(self->nativeWallet());
        }, [action, done = std::move(done)](auto result) mutable { done(std::move(result)); },
        [action, failed = std::move(failed)](std::exception_ptr error) { if (failed) failed(error); });
        return postCore(std::move(packet), execution::WorkClass::Action);
    }

    template <typename Work, typename Done>
    execution::SubmitResult read(Work work, Done done, std::function<void(std::exception_ptr)> failed = {}, execution::WorkClass kind = execution::WorkClass::Read)
    {
        if (kind == execution::WorkClass::Action) {
            const auto action = startAction();
            if (!action) return {{}, execution::Rejection::Closed};
            return perform(action, std::move(work), std::move(done), std::move(failed));
        }
        if (!available() || !borrow()) return {{}, execution::Rejection::Closed};
        return postCore(execution::MakeTask([self = shared_from_this(), work = std::move(work)]() mutable {
            if (self->m_closed->load() || self->m_actions_closed.load() || (self->m_shutdown_gate && self->m_shutdown_gate->load())) {
                throw execution::NotStarted{execution::NotStarted::Cause::Cancelled};
            }
            return work(self->nativeWallet());
        }, std::move(done), std::move(failed)), execution::WorkClass::Read);
    }
private:
    struct Resources;
    interfaces::Wallet& nativeWallet() const;
    execution::SubmitResult postCore(std::shared_ptr<execution::Task> packet,
                                     execution::WorkClass work_class = execution::WorkClass::Action);
    Start startWith(const std::function<void(Resources&)>& acquire);
    void enqueueEvent(int kind, const Txid& txid = {}, ChangeType change = CT_UPDATED);
    void scheduleRefresh();
    void refreshed(Metadata metadata, Update events);
    void refreshFailed(bool transactions);
    void publish(Update update);
    void publishState();
    void releaseWork();
    void drainWork(std::function<void(Notify)> stop_work);
    bool cleanup(Resources& resources);
    void completeStop(bool failed);
    bool control(std::function<void()> effect);
    bool acceptAction();

    const Opening m_identity{std::make_shared<const Identity>()};
    const std::shared_ptr<std::atomic_bool> m_closed;
    const std::shared_ptr<std::atomic_bool> m_shutdown_gate;
    std::atomic_bool m_actions_closed{false};
    const Notify m_notify;
    const Preferences m_preferences;
    const Clock m_clock;
    const NativeEvents m_native_events;
    const std::shared_ptr<execution::SerialQueue> m_cleanup_queue, m_core_queue, m_outcomes, m_signer_queue;
    const walletsigning::ExternalSignFn m_external_signer;
    const std::shared_ptr<execution::ValueCleanupQueue> m_value_cleanup, m_native_cleanup, m_outcome_delivery;
    mutable std::mutex m_cancel_mutex;
    bool m_cancels_triggered{false};
    std::vector<std::weak_ptr<walletsigning::CancelToken>> m_active_cancels;
    mutable std::mutex m_history_mutex;
    std::shared_ptr<const HistorySnapshot> m_history_snapshot;
    uint256 m_tip_hash{};
    std::atomic<uint64_t> m_history_epoch{0};
    const std::shared_ptr<ChangeCounter> m_source_epoch{std::make_shared<ChangeCounter>()};
    std::shared_ptr<Resources> m_resources;
    State m_state{m_identity}; // Shared command Domain only
    std::atomic<uint64_t> m_preference_revision{0};
    std::atomic<uint64_t> m_consequences{0}; // transport start, not Core source of truth
    std::atomic_bool m_transactions_pending{false}, m_drained{false};
    bool m_started{false};
    mutable std::mutex m_mutex;
    mutable std::mutex m_receive_types_mutex;
    std::set<OutputType> m_unavailable_receive_types; // guarded by m_receive_types_mutex
    size_t m_work_references{0}; // Accepted actions and retained values.
    bool m_stop_requested{false};
    std::function<void(Notify)> m_stop_work;
    std::vector<Notify> m_stop_callbacks;
    Update m_pending;
    std::optional<Update> m_latest;
    std::chrono::steady_clock::time_point m_retry_after{};
    unsigned int m_refresh_failures{0};
    uint64_t m_transaction_revision{0};
    uint64_t m_address_revision{0};
    BusyState m_busy{};
    uint64_t m_busy_token{0};
    std::vector<std::pair<uint64_t, BusyKind>> m_busy_holds;
    Transactions m_transactions_consumer;
    bool m_metadata_dirty{false};
    bool m_refresh_pending{false}, m_notice_pending{false}, m_remove{false};
};
Session::Preferences ChainPreferences(interfaces::Chain& chain);
} // namespace walletopening

#endif // BITCOIN_QML_WALLETOPENING_H
