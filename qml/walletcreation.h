// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_WALLETCREATION_H
#define BITCOIN_QML_WALLETCREATION_H

#include <qml/execution.h>
#include <qml/guithread.h>
#include <qml/offguideleter.h>
#include <qml/secretinput.h>
#include <qml/execution.h>
#include <qml/walletloading.h>

#include <outputtype.h>
#include <util/result.h>
#include <wallet/imports.h>

#include <QString>
#include <QStringList>
#include <QObject>
#include <QVariantList>

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <vector>

namespace interfaces { class Chain; class Node; class Wallet; }
namespace execution { class WorkerQueue; }
struct bilingual_str;
struct WalletNameList;

struct WalletLifecycleOperationError {
    Q_GADGET
    Q_PROPERTY(QString code MEMBER code)
    Q_PROPERTY(QString message MEMBER message)
    Q_PROPERTY(QString field MEMBER field)
    Q_PROPERTY(QString recovery MEMBER recovery)
public:
    QString code, message, field, recovery;
    bool empty() const { return code.isEmpty() && message.isEmpty(); }
    friend bool operator==(const WalletLifecycleOperationError&, const WalletLifecycleOperationError&) = default;
};
Q_DECLARE_METATYPE(WalletLifecycleOperationError)

struct WalletActionResult {
    Q_GADGET
    Q_PROPERTY(bool accepted MEMBER accepted)
    Q_PROPERTY(WalletLifecycleOperationError error MEMBER error)
public:
    QString command_id;
    bool accepted{false};
    WalletLifecycleOperationError error;
};
Q_DECLARE_METATYPE(WalletActionResult)

struct WalletLifecycleOperationResult {
    Q_GADGET
    Q_PROPERTY(QStringList warnings MEMBER warnings)
    Q_PROPERTY(QStringList recoveryPaths MEMBER recovery_paths)
    Q_PROPERTY(Effect effect MEMBER effect)
    Q_PROPERTY(bool outcomeKnown MEMBER outcome_known)
    Q_PROPERTY(bool warningsTruncated MEMBER warnings_truncated)
public:
    enum Effect { NoEffect, WalletCreated, SetupIncomplete, LoadUnavailable, PossibleEffect, WalletRestored, WalletMigrated, BackupCopied, WalletOpened };
    Q_ENUM(Effect)
    QString result_id, wallet_id;
    QStringList warnings, recovery_paths;
    Effect effect{NoEffect};
    bool outcome_known{true}, warnings_truncated{false};
};
Q_DECLARE_METATYPE(WalletLifecycleOperationResult)

namespace walletcreation {
Q_NAMESPACE
enum class Kind { Software, WatchOnly, ExternalSigner };
Q_ENUM_NS(Kind)
enum class Phase { Requested, Validating, Creating, SettingUp, Opening, Succeeded, Failed, Partial, Uncertain, Rejected, Cancelled, AwaitingConfirmation, AwaitingPassphrase };
Q_ENUM_NS(Phase)
bool Busy(Phase phase);
/** Translated, non-empty warnings, one per line. */
QString JoinWarnings(const std::vector<bilingual_str>& warnings);
bool Terminal(Phase phase);

// Private transport/start identity, shared with the legacy wrappers while
// load/import/migration are migrated separately. Name reservations never mutate
// the manager's set of currently open wallets.
class StartGuard final {
public:
    quint64 allocate();
    bool request(quint64 id);
    bool reserveName(quint64 id, const QString& name);
    bool isNameReserved(const QString& name) const;
    void releaseName(quint64 id);
    void uiUpdated(quint64 id);
    bool creationPending() const { return m_display.load() != 0; }
    bool legacyBusy() const { return m_legacy.load(); }
    void setLegacyBusy(bool value) { m_legacy.store(value); }
private:
    std::atomic<quint64> m_sequence{0}, m_display{0};
    std::atomic_bool m_legacy{false};
    mutable std::mutex m_mutex;
    std::map<quint64, QString> m_names;
};
struct SignerSnapshot {
    bool pending{false}, configured{false};
    int count{0};
    QString name, error, id;
    std::shared_ptr<const std::atomic<quint64>> version;
    quint64 accepted_version{0};
};
//! A watch-only import: an extended public key, descriptors one per line,
//! or the JSON that listdescriptors prints and importdescriptors takes.
struct WatchOnlyImport {
    enum class Kind { Empty, ExtendedKey, Descriptors, DescriptorJson };
    //! What one request imports, for the list the form shows.
    struct Source {
        OutputType type{OutputType::UNKNOWN};
        //! The key origin, or the key when there is none.
        QString key;
        //! The origin and the key, so keys that claim the same origin stay apart.
        QString key_id;
        bool ranged{false};
        //! A <0;1> descriptor covers receive and change.
        bool multipath{false};
        //! A single path ending in /1/*, the change chain.
        bool change_path{false};
    };
    Kind kind{Kind::Empty};
    QString error;
    std::vector<wallet::ImportDescriptorRequest> requests;
    //! One per request.
    std::vector<Source> sources;
    //! Requests without a creation time. They take the birth time the user picks.
    std::vector<size_t> undated;
    std::vector<OutputType> output_types;
    size_t descriptor_count{0};
    //! A plain xpub without a key origin path does not say its script type.
    bool needs_address_type{false};
    //! Something the user should check before importing, such as conflicting key metadata.
    QString warning;
    //! The extended key with its origin, the same however it was pasted.
    QString key_id;
    //! Zero-based line of the text that failed, or -1.
    int error_line{-1};
};
//! Reads \p text. \p address_type ("bech32", ...) is used for a key that does
//! not say its own.
WatchOnlyImport ParseWatchOnly(const QString& text, const QString& address_type = {});
//! What the creation form shows about an import.
struct WatchOnlySummary {
    WatchOnlyImport::Kind kind{WatchOnlyImport::Kind::Empty};
    bool valid{false}, needs_address_type{false}, needs_birth_date{false};
    QString error, warning, import_id;
    int error_line{-1}, descriptor_count{0};
    QStringList address_types;
    //! Seconds, or -1 when no descriptor has a creation time.
    qint64 created_time{-1};
    //! One per address type and key: addressType, key, receive, change, active, ranged, createdTime.
    QVariantList rows;
    friend bool operator==(const WatchOnlySummary&, const WatchOnlySummary&) = default;
};
WatchOnlySummary SummarizeWatchOnly(const WatchOnlyImport& parsed);
//! Gives requests without a timestamp \p now and returns the oldest timestamp.
int64_t ResolveImportTimes(std::vector<wallet::ImportDescriptorRequest>& requests, int64_t now);
//! The longest watch-only import text accepted, about 1000 JSON descriptors.
inline constexpr qsizetype MAX_WATCH_ONLY_IMPORT{1 << 20};

//! The oldest birth time, in seconds, whose rescan starts at a block the node
//! has, or nullopt when it has every block. A pruned node dropped the older
//! blocks, and a node syncing from a snapshot may not have them yet. Called on Core.
using HistoryStart = std::function<std::optional<int64_t>()>;
//! Reads it from the chain, the way the wallet's rescan finds its first block.
HistoryStart ChainHistoryStart(interfaces::Chain& chain);

struct Request {
    quint64 id{0}, editor_revision{0};
    Kind kind{Kind::Software};
    //! For a watch-only wallet, extended_public_key holds the import text,
    //! address_type the type chosen for a key that does not say its own, and
    //! birth_time (seconds) the creation time for undated descriptors, or -1.
    QString submitted_name, extended_public_key, signer_id, address_type;
    qint64 birth_time{-1};
    bool encrypt{true}, legacy_normalize{false};
    SignerSnapshot signer;
    WalletLifecycleOperationError transport_error;
    secretinput::Captured passphrase, confirmation;
};
struct ValidationInfo {
    QString wallet_directory;
    std::vector<std::pair<QString, QString>> existing;
    bool credentials_match{true}, credentials_present{false};
    bool signer_current{true};
};
struct Decision {
    QString name, wallet_directory, recovery_path;
    uint64_t flags{0};
    WalletLifecycleOperationError error;
};
struct NativeResult {
    QString name, key_scheme, warnings, error, recovery_path;
    walletopening::NativeEvents native_events;
    bool effect_started{false}, created{false}, incomplete{false}, uncertain{false};
};
struct Backend {
    walletopening::Source wallet;
    std::shared_ptr<walletloading::Release> release;
    std::shared_ptr<walletloading::ObservedLoad> notification;
    // Keeps a deferred handleLoadWallet unload subscription alive until the
    // backend is published or retired off the GUI thread.
    std::shared_ptr<walletloading::ObservedLoad> deferred_watch;
    ~Backend();

    interfaces::Wallet* get() const;
    bool canPublish() const { return transferred || notification || get(); }
    walletopening::Source take(std::unique_ptr<interfaces::Handler>& handler);
    void recover(std::shared_ptr<walletloading::ObservedLoad> source) { notification = std::move(source); transferred = true; }
private:
    bool transferred{false};
};
struct Snapshot {
    quint64 revision{0};
    Phase phase{Phase::Requested};
    QString target_id, key_scheme, error_text, warning_text;
    QString prompt_id, error_title, error_description, rejected_command;
    WalletLifecycleOperationError command_error;
    WalletLifecycleOperationError error;
    WalletLifecycleOperationResult result;
    bool update_requested{false}, outcome_known{false};
    //! How much of a watch-only import's rescan is done, in percent, or -1.
    int progress{-1};
};
ValidationInfo ReadInfo(interfaces::Node& node, const Request& request, const std::shared_ptr<WalletNameList>& open_names);
Decision Validate(const Request& request, const ValidationInfo& info);
NativeResult Create(interfaces::Node& node, const Request& request, const Decision& decision, std::unique_ptr<interfaces::Wallet>& created_wallet,
                    const HistoryStart& history_start = {});
//! Reports a watch-only import's rescan progress, and polls cooperative cancel.
//! When cancel_flag (or cancelled()) is set, Core's ShowProgress callback calls
//! wallet.abortRescan() directly on the owning strand's thread.
struct SetupProgress {
    std::function<void(int)> report;
    std::function<bool()> cancelled;
    std::shared_ptr<std::atomic_bool> cancel_flag{};
};
QString Setup(interfaces::Wallet& wallet, const Request& request, const SetupProgress& progress = {});
//! The descriptors a watch-only request imports, with its address type and birth time.
util::Result<std::vector<wallet::ImportDescriptorRequest>> WatchOnlyRequests(const Request& request);
//! Why the node cannot rescan the import, or empty. Calls \p history_start, so Core only.
QString PrunedImportError(const HistoryStart& history_start, const Request& request);

struct Services {
    interfaces::Node* node{nullptr};
    guithread::Post gui_post;
    std::shared_ptr<StartGuard> creation_guard;
    std::shared_ptr<WalletNameList> open_names;
    std::shared_ptr<std::atomic_bool> initialized, shutdown;
    std::shared_ptr<execution::WorkerQueue> core{}, outcomes{};
    execution::OffGuiDelete off_gui_delete{};
    //! Bounds a watch-only import's birth time; unset checks nothing.
    HistoryStart history_start{};

    secretinput::CaptureResult capture(const QString& text) const
    {
        return secretinput::Capture(text);
    }
    template <typename T, typename Factory>
    std::shared_ptr<T> deleteOffGui(Factory factory) const
    {
        if (!off_gui_delete) return {};
        return execution::DeleteOffGui<T>(off_gui_delete, std::move(factory));
    }

    execution::SubmitResult postCoreWork(std::function<void()> run_on_core, std::function<void()> deliver_on_outcomes) const;
    execution::SubmitResult postOutcome(std::function<void()> work) const;
    template <typename Work, typename Done, typename Failed>
    execution::SubmitResult run(Work work, Done done, Failed failed) const
    {
        using Result = std::invoke_result_t<Work&>;
        if constexpr (std::is_void_v<Result>) {
            struct State {
                std::optional<Work> work;
                Done done;
                Failed failed;
                std::exception_ptr error;
            };
            auto state = std::make_shared<State>(State{std::move(work), std::move(done), std::move(failed), {}});
            return postCoreWork(
                [state] {
                    try { (*state->work)(); } catch (...) { state->error = std::current_exception(); }
                    state->work.reset();
                },
                [state] {
                    if (state->error) {
                        if constexpr (requires(const Failed& f) { static_cast<bool>(f); }) {
                            if (state->failed) state->failed(state->error);
                        } else {
                            state->failed(state->error);
                        }
                    } else {
                        if constexpr (requires(const Done& f) { static_cast<bool>(f); }) {
                            if (state->done) state->done();
                        } else {
                            state->done();
                        }
                    }
                });
        } else {
            struct State {
                std::optional<Work> work;
                Done done;
                Failed failed;
                std::optional<Result> value;
                std::exception_ptr error;
            };
            auto state = std::make_shared<State>(State{std::move(work), std::move(done), std::move(failed), {}, {}});
            return postCoreWork(
                [state] {
                    try { state->value.emplace((*state->work)()); } catch (...) { state->error = std::current_exception(); }
                    state->work.reset();
                },
                [state] {
                    if (state->error) {
                        if constexpr (requires(const Failed& f) { static_cast<bool>(f); }) {
                            if (state->failed) state->failed(state->error);
                        } else {
                            state->failed(state->error);
                        }
                    } else if (state->value) {
                        state->done(std::move(*state->value));
                    }
                });
        }
    }
};
// Common value/effect contract. Creation and restore/migration remain separate
// background services; a QML model cannot execute or inspect their Core work.
class OperationService {
public:
    virtual ~OperationService() = default;
    virtual void start() = 0;
    virtual void cancel() = 0;
    virtual void detach() = 0;
    virtual Snapshot snapshot() const = 0;
    virtual QString errorText() const = 0;
    virtual QString warningText() const = 0;
    virtual walletopening::NativeEvents watcherForLoad() const = 0;
    virtual walletloading::TakeWallet walletForLoad() const = 0;
    virtual void updateConsumed(walletloading::Availability availability, QString error) = 0;
    virtual void recheckLoad() = 0;
    virtual bool recheckNeedsHandle() const { return false; }
    virtual void recheckWithLoad(std::shared_ptr<walletloading::Release>, std::shared_ptr<walletloading::LoadWatcher>) { recheckLoad(); }
    virtual size_t loadCount() const { return 1; }
    virtual QString loadName(size_t) const { return snapshot().target_id; }
    virtual bool loadPrimary(size_t index) const { return index == 0; }
    virtual walletloading::TakeWallet loadWallet(size_t) const { return walletForLoad(); }
    virtual walletopening::NativeEvents loadWatcherEntry(size_t) const { return watcherForLoad(); }
    virtual std::shared_ptr<walletloading::Release> publicationRelease(size_t) const { return {}; }
    virtual void updatesConsumed(std::vector<walletloading::Availability> values, QString error) { updateConsumed(values.empty() ? walletloading::Availability::Unavailable : values.front(), std::move(error)); }
    virtual bool recheckAvailable() const { const auto events = watcherForLoad(); return bool(walletForLoad()) && !(events.unloaded && events.unloaded->load()); }
    virtual void answer(QString, QString, std::shared_ptr<walletloading::Release>, std::shared_ptr<walletloading::LoadWatcher>, secretinput::Captured) {}
};
// Background service; no GUI object, manager, publisher or selection dependency.
class Service final : public OperationService, public std::enable_shared_from_this<Service> {
public:
    using Notify = std::function<void()>;
    static std::shared_ptr<Service> Make(Services services, Request request, Notify notify, std::shared_ptr<walletloading::Release> release, std::shared_ptr<walletloading::LoadWatcher> load_watcher);
    ~Service() override;
    void start() override;
    void prepareUpdate(std::shared_ptr<walletloading::Release> release);
    void updateConsumed(walletloading::Availability availability, QString error) override;
    void cancel() override;
    void detach() override;
    Snapshot snapshot() const override;
    QString errorText() const override;
    QString warningText() const override;
    walletopening::NativeEvents watcherForLoad() const override;
    void recheckLoad() override;
    walletloading::TakeWallet walletForLoad() const override;
    quint64 id() const { return m_request.id; }
    Kind kind() const { return m_request.kind; }
private:
    Service(Services services, Request request, Notify notify, std::shared_ptr<walletloading::Release> release, std::shared_ptr<walletloading::LoadWatcher> load_watcher);
    void infoReady(std::optional<ValidationInfo> value);
    void created(std::optional<NativeResult> value, std::exception_ptr error);
    void setupReady(std::optional<QString> value);
    void readyToPublish();
    void complete(Phase phase, WalletLifecycleOperationError error = {});
    void update(Phase phase);
    void progress(int percent);
    void notify();
    const Services m_services;
    const Request m_request;
    const Notify m_notify;
    const std::shared_ptr<walletloading::Release> m_release;
    const std::shared_ptr<walletloading::LoadWatcher> m_load_watcher;
    mutable std::mutex m_mutex;
    Snapshot m_snapshot;
    std::shared_ptr<Service> m_keep_alive;
    std::shared_ptr<Backend> m_backend;
    Decision m_decision;
    NativeResult m_actual;
    const std::shared_ptr<std::atomic_bool> m_cancelled{std::make_shared<std::atomic_bool>(false)};
    std::atomic_bool m_detached{false}, m_setup_cancelled{false};
    bool m_started{false}, m_backend_retained{false}, m_native_created{false}, m_update_awaited{false}, m_rechecked{false};
};
} // namespace walletcreation
#endif // BITCOIN_QML_WALLETCREATION_H
