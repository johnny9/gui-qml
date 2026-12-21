// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_WALLETOPENING_H
#define BITCOIN_QML_WALLETOPENING_H

#include <qml/models/backupstate.h>

#include <qml/execution.h>
#include <qml/walletopeningstate.h>

#include <interfaces/handler.h>
#include <interfaces/wallet.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <optional>
#include <map>
#include <limits>
#include <mutex>
#include <set>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace interfaces { class Chain; class Node; }
namespace execution { class WorkerQueue; class OffGuiDeleter; }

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
//! One wallet descriptor, in the public form listdescriptors reports.
struct WalletDescriptor {
    std::string descriptor;
    bool active{false}, internal{false};
    int64_t timestamp{0};
    std::optional<std::pair<int64_t, int64_t>> range;
    std::optional<int64_t> next_index;
    friend bool operator==(const WalletDescriptor&, const WalletDescriptor&) = default;
};
using Descriptors = std::function<std::optional<std::vector<WalletDescriptor>>(const std::string& wallet_name)>;
//! Reads the wallet's public descriptors with the listdescriptors RPC. Runs
//! the RPC, so call it on a Core worker. Empty when the wallet has none or
//! the RPC fails, for example for a legacy wallet.
std::optional<std::vector<WalletDescriptor>> ListDescriptors(interfaces::Node& node, const std::string& wallet_name);
//! The address types ("bech32m", "bech32", "p2sh-segwit", "legacy") of the
//! active descriptors for receiving, or for change when \p internal.
//! The rows, previous keys and import JSON the Descriptors pages show (#1057).
backup::DescriptorExports DescribeDescriptors(const std::vector<WalletDescriptor>& descriptors);
std::vector<std::string> ActiveOutputTypes(const std::vector<WalletDescriptor>& descriptors, bool internal);
//! The change type to name for a wallet whose change descriptors have
//! \p change_types, or empty when Core picks a working one itself.
std::string ChangeTypeFallback(const std::vector<std::string>& change_types, bool change_type_configured);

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
    // The types of the active receive and change descriptors, when Core could
    // list them. This answers #1088's per-type question before generation.
    bool descriptor_types_known{false};
    std::vector<std::string> receive_types{}, change_types{};
    // Core picks Taproot or SegWit change when the wallet has it, else the
    // default address type. A wallet whose only change descriptors are nested
    // SegWit or legacy needs one of those named, unless -changetype is set.
    std::string change_type_fallback{};
    // What the Descriptors pages show, from the same listdescriptors read.
    backup::DescriptorExports descriptor_exports{};
};
struct Update {
    std::optional<Metadata> metadata;
    std::optional<bool> preference_saved;
    uint64_t preference_revision{0};
    uint64_t transaction_revision{0};
    std::map<Txid, ChangeType> transactions;
    bool addresses{false}, status{false}, rescan{false}, unloaded{false}, failed{false};
    Phase phase{Phase::Open};
    std::optional<ClosePrompt> question;
};

class Session : public std::enable_shared_from_this<Session>
{
public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;
    using Notify = std::function<void()>; // enqueue-only retained GUI transport
    struct Preferences {
        std::function<std::string(const std::string&)> read;
        std::function<bool(const std::string&, const std::string&)> write;
        //! Reads the wallet's descriptors with the metadata, on Core.
        Descriptors descriptors{};
    };
    struct Queues {
        std::shared_ptr<execution::WorkerQueue> cleanup;
        std::function<void(Notify)> stop_work;
        std::shared_ptr<execution::WorkerQueue> core;
        std::shared_ptr<execution::WorkerQueue> outcomes;
        // Releases the native wallet, which can wait for Core. Defaults to cleanup.
        std::shared_ptr<execution::WorkerQueue> native_cleanup{};
        // Blocking wallet-scoped file I/O and QR exports. Defaults to outcomes.
        std::shared_ptr<execution::WorkerQueue> io{};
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
    // Test-only counted borrower for lifetime/cleanup inspection. Production
    // wallet access must run on this Session's Core strand via read(),
    // perform(), or readOnStrand().
    std::shared_ptr<interfaces::Wallet> borrowForTesting() const;
    bool onCoreStrand() const;
    // Execute a synchronous wallet read while already running on this
    // Session's Core strand (for example inside readPost()). Throws
    // std::logic_error if invoked off-strand or on another Session's strand.
    // Returns std::nullopt when the opening is closed or unloaded.
    template <typename Work>
    auto readOnStrand(Work&& work) const -> std::optional<std::invoke_result_t<Work, interfaces::Wallet&>>
    {
        const auto wallet = strandWallet();
        if (!wallet) return std::nullopt;
        return std::forward<Work>(work)(*wallet);
    }
    // Execute a synchronous wallet mutation/read while already running on this
    // Session's Core strand (for example inside actionPost()). Throws
    // std::logic_error if invoked off-strand or when no native wallet exists.
    template <typename Work>
    auto withWallet(Work&& work) const -> std::invoke_result_t<Work, interfaces::Wallet&>
    {
        return std::forward<Work>(work)(nativeWallet());
    }
    Opening identity() const { return m_identity; }
    std::shared_ptr<execution::WorkerQueue> coreQueue() const { return m_core_queue; }
    std::shared_ptr<execution::WorkerQueue> utilityQueue() const { return m_outcomes; }
    std::shared_ptr<execution::WorkerQueue> ioQueue() const { return m_io_queue; }
    std::shared_ptr<execution::WorkerQueue> cleanupQueue() const { return m_cleanup_queue; }
    std::shared_ptr<std::atomic_bool> closedFlag() const { return m_closed; }
    bool updatesOpen() const { return !m_closed->load() && (!m_shutdown_gate || !m_shutdown_gate->load()) && (!m_native_events.unloaded || !m_native_events.unloaded->load()); }
    bool available() const { return !m_actions_closed.load() && updatesOpen(); }
    void close();
    bool acceptAction();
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
    // App-side start/lifetime only, not a Core/RPC authorization hold.
    std::shared_ptr<const Action> startAction();
    // Plain PostWorker adapters for execution::AsyncTask keeping nativeWallet()
    // private while preserving ActiveStrandScope, startAction(), and shutdown checks.
    std::function<bool(std::function<void()>)> readPost();
    std::function<bool(std::function<void()>)> actionPost();
    std::function<bool(std::function<void()>)> actionPost(std::shared_ptr<const Action> action);
    void requestClose();
    void refreshMetadata() { enqueueEvent(4); }
    void retryNotifications() { scheduleRefresh(); }
    uint64_t transactionRevision() const;
    // Captured atomic details only: no Session/Wallet lifetime or GUI Core read.
    std::function<bool()> statusGuard() const;
    execution::SubmitResult planAction(const std::shared_ptr<const Action>& action,
                                    std::function<void()> work);
    execution::SubmitResult planIo(const std::shared_ptr<const Action>& action,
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
    void dispose(bool remove_wallet = false);
    //! Closes the opening and acknowledges native cleanup once it finishes.
    //! The callback enqueues delivery to the caller's owning thread.
    void stop(bool remove_wallet, Notify done);
    std::optional<Update> take();
    void acknowledgeTransactions();
    bool notificationsPending() const { return m_transactions_pending.load(); }

    template <typename Work, typename Done>
    execution::SubmitResult perform(const std::shared_ptr<const Action>& action, Work work, Done done,
                                 std::function<void(std::exception_ptr)> failed = {})
    {
        if (!action || action->m_identity != m_identity) return {execution::Rejection::Invalid};
        return submitCore(
            [self = shared_from_this(), action, work = std::move(work)]() mutable {
                return work(self->nativeWallet());
            },
            [action, done = std::move(done)](auto result) mutable { done(std::move(result)); },
            [action, failed = std::move(failed)](std::exception_ptr error) { if (failed) failed(error); });
    }

    template <typename Work, typename Done>
    execution::SubmitResult read(Work work, Done done, std::function<void(std::exception_ptr)> failed = {}, execution::WorkClass kind = execution::WorkClass::Read)
    {
        if (kind == execution::WorkClass::Action) {
            const auto action = startAction();
            if (!action) return {execution::Rejection::Closed};
            return perform(action, std::move(work), std::move(done), std::move(failed));
        }
        if (!hasNativeWallet()) return {execution::Rejection::Closed};
        return submitCore(
            [self = shared_from_this(), work = std::move(work)]() mutable {
                if (self->m_closed->load() || (self->m_shutdown_gate && self->m_shutdown_gate->load())) {
                    throw execution::NotStarted{execution::NotStarted::Cause::Cancelled};
                }
                return work(self->nativeWallet());
            },
            std::move(done), std::move(failed));
    }
private:
    struct Resources;
    struct CachedDescriptors {
        bool loaded{false};
        bool descriptor_types_known{false};
        std::vector<std::string> receive_types, change_types;
        std::string change_type_fallback;
        backup::DescriptorExports descriptor_exports;
    };
    bool hasNativeWallet() const;
    std::shared_ptr<interfaces::Wallet> borrowInternal() const;
    std::shared_ptr<interfaces::Wallet> strandWallet() const;
    interfaces::Wallet& nativeWallet() const;
    Metadata readMetadata(interfaces::Wallet& wallet, bool refresh_descriptors);
    execution::SubmitResult postCoreWork(std::function<void()> run_on_core, std::function<void()> deliver_on_outcomes);
    template <typename Work, typename Done>
    execution::SubmitResult submitCore(Work work, Done done, std::function<void(std::exception_ptr)> failed)
    {
        using Result = std::invoke_result_t<Work&>;
        using Stored = std::conditional_t<std::is_void_v<Result>, std::monostate, Result>;
        struct State {
            std::optional<Work> work;
            Done done;
            std::function<void(std::exception_ptr)> failed;
            std::optional<Stored> value;
            std::exception_ptr error;
        };
        auto state = std::make_shared<State>(State{std::move(work), std::move(done), std::move(failed), {}, {}});
        return postCoreWork(
            [state] {
                try {
                    if constexpr (std::is_void_v<Result>) {
                        (*state->work)();
                        state->value.emplace();
                    } else {
                        state->value.emplace((*state->work)());
                    }
                } catch (...) {
                    state->error = std::current_exception();
                }
                state->work.reset();
            },
            [state] {
                if (state->error) {
                    if (state->failed) state->failed(state->error);
                } else if (state->value) {
                    if constexpr (std::is_void_v<Result>) state->done();
                    else state->done(std::move(*state->value));
                }
            });
    }
    Start startWith(const std::function<void(Resources&)>& acquire);
    void enqueueEvent(int kind, const Txid& txid = {}, ChangeType change = CT_UPDATED);
    void scheduleRefresh();
    void refreshed(Metadata metadata, Update events);
    void refreshFailed(bool transactions);
    void publish(Update update);
    void publishState();
    void releaseWork();
    std::shared_ptr<void> holdDeletionOn(const std::shared_ptr<execution::OffGuiDeleter>& deleter,
                                         std::function<void()> on_delete);
    void drainWork(std::function<void(Notify)> stop_work);
    bool cleanup(Resources& resources);
    void completeStop(bool failed);

    const Opening m_identity{std::make_shared<const Identity>()};
    const std::shared_ptr<std::atomic_bool> m_closed;
    const std::shared_ptr<std::atomic_bool> m_shutdown_gate;
    std::atomic_bool m_actions_closed{false};
    const Notify m_notify;
    const Preferences m_preferences;
    const Clock m_clock;
    const NativeEvents m_native_events;
    const std::shared_ptr<execution::WorkerQueue> m_cleanup_queue, m_core_queue, m_outcomes, m_io_queue;
    const std::shared_ptr<execution::OffGuiDeleter> m_native_deleter;
    const std::shared_ptr<std::atomic<uint64_t>> m_source_epoch{std::make_shared<std::atomic<uint64_t>>(0)};
    std::shared_ptr<Resources> m_resources;
    State m_state{m_identity}; // guarded by m_mutex
    CachedDescriptors m_cached_descriptors; // guarded by m_mutex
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
    Transactions m_transactions_consumer;
    bool m_metadata_dirty{false};
    bool m_refresh_pending{false}, m_notice_pending{false}, m_remove{false};
};
Session::Preferences ChainPreferences(interfaces::Chain& chain);
} // namespace walletopening

#endif // BITCOIN_QML_WALLETOPENING_H
