// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/walletcreation.h>
#include <qml/executor.h>
#include <qml/walletidentity.h>
#include <qml/walletnames.h>
#include <qml/util.h>
#include <interfaces/chain.h>
#include <interfaces/node.h>
#include <interfaces/wallet.h>
#include <base58.h>
#include <chain.h>
#include <chainparams.h>
#include <common/args.h>
#include <key_io.h>
#include <pubkey.h>
#include <script/signingprovider.h>
#include <univalue.h>
#include <util/string.h>
#include <script/descriptor.h>
#include <util/result.h>
#include <util/translation.h>
#include <wallet/imports.h>
#include <wallet/scriptpubkeyman.h>
#include <wallet/walletutil.h>
#include <QCoreApplication>
#include <QDateTime>
#include <QRegularExpression>
#include <QStringList>
#include <QVariantList>
#include <QDir>
#include <QFileInfo>
#include <QSettings>
#include <algorithm>
#include <array>
#include <exception>
#include <iterator>
#include <string>
#include <cassert>
#include <limits>
#include <stdexcept>
#include <utility>

namespace walletcreation {
namespace {
QString Text(const char* text) { return QCoreApplication::translate("WalletCreationModel", text); }
WalletLifecycleOperationError Error(const char* code, QString message, const char* field = "", QString recovery = {})
{ return {QString::fromLatin1(code), std::move(message), QString::fromLatin1(field), std::move(recovery)}; }
}

execution::SubmitResult Services::post(execution::WorkerKind queue_kind, std::shared_ptr<execution::Task> task) const
{
    assert(queue_kind == execution::WorkerKind::Pool || queue_kind == execution::WorkerKind::Control);
    if (!task) return {execution::Rejection::Invalid};
    if (queue_kind == execution::WorkerKind::Pool) {
        if (!outcomes->reserveSlot()) return {execution::Rejection::Closed};
        struct Reserved {
            std::shared_ptr<execution::WorkerQueue> queue;
            explicit Reserved(std::shared_ptr<execution::WorkerQueue> q) : queue(std::move(q)) {}
            Reserved(const Reserved&) = delete;
            Reserved& operator=(const Reserved&) = delete;
            ~Reserved() { if (queue) queue->cancelReservation(); }
            void post(std::function<void()> fn)
            {
                auto target = std::exchange(queue, {});
                if (!target->postReserved(std::move(fn))) std::terminate();
            }
        };
        auto reserved = std::make_shared<Reserved>(outcomes);
        const bool accepted = core->post([task = std::move(task), reserved]() mutable {
            try { task->execute(); } catch (...) {}
            reserved->post([task = std::move(task)]() mutable {
                try { task->deliver(); } catch (...) {}
            });
        });
        return {accepted ? execution::Rejection::None : execution::Rejection::Transport};
    }
    const bool accepted = outcomes->post([task = std::move(task)] {
        try {
            task->execute();
            task->deliver();
        } catch (...) {}
    });
    return {accepted ? execution::Rejection::None : execution::Rejection::Transport};
}
QString JoinWarnings(const std::vector<bilingual_str>& warnings)
{
    QStringList lines;
    for (const auto& warning : warnings) if (!warning.translated.empty()) lines.push_back(QString::fromStdString(warning.translated));
    return lines.join(QLatin1Char('\n'));
}
bool Busy(Phase phase) { return phase == Phase::Requested || phase == Phase::Validating || phase == Phase::Creating || phase == Phase::SettingUp || phase == Phase::Opening; }
bool Terminal(Phase phase) { return !Busy(phase) && phase != Phase::AwaitingConfirmation && phase != Phase::AwaitingPassphrase; }
quint64 StartGuard::allocate()
{
    auto id = m_sequence.load();
    while (id != std::numeric_limits<quint64>::max()) if (m_sequence.compare_exchange_weak(id, id + 1)) return id + 1;
    return 0;
}
bool StartGuard::request(quint64 id)
{
    if (!id || m_legacy.load()) return false;
    quint64 empty{0}; return m_display.compare_exchange_strong(empty, id);
}
bool StartGuard::reserveName(quint64 id, const QString& name)
{
    std::lock_guard lock{m_mutex};
    if (m_display.load() != id) return false;
    for (const auto& [operation, pending] : m_names) if (operation != id && pending.compare(name, Qt::CaseInsensitive) == 0) return false;
    m_names.emplace(id, name); return true;
}
bool StartGuard::isNameReserved(const QString& name) const
{
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty()) return false;
    std::lock_guard lock{m_mutex};
    for (const auto& [operation, pending] : m_names) {
        (void)operation;
        if (pending.trimmed().compare(trimmed, Qt::CaseInsensitive) == 0) return true;
    }
    return false;
}
void StartGuard::releaseName(quint64 id) { std::lock_guard lock{m_mutex}; m_names.erase(id); }
void StartGuard::uiUpdated(quint64 id) { m_display.compare_exchange_strong(id, 0); }
ValidationInfo ReadInfo(interfaces::Node& node, const Request& request, const std::shared_ptr<WalletNameList>& names)
{
    ValidationInfo info; info.wallet_directory = QString::fromStdString(node.walletLoader().getWalletDir());
    info.signer_current = !request.signer.version || (request.signer.accepted_version != 0 && request.signer.version->load() == request.signer.accepted_version);
    QSettings settings;
    for (const auto& [name, format] : node.walletLoader().listWalletDir()) {
        (void)format;
        const auto id = walletidentity::Canonical(QString::fromStdString(name), info.wallet_directory);
        info.existing.emplace_back(id, walletidentity::ReadAlias(settings, id));
    }
    std::optional<QString> previous;
    while (names) {
        QString id;
        { std::lock_guard lock{names->mutex}; const auto next = previous ? names->names.upper_bound(*previous) : names->names.begin(); if (next == names->names.end()) break; id = *next; }
        previous = id;
        info.existing.emplace_back(id, walletidentity::ReadAlias(settings, id));
    }
    if (settings.status() != QSettings::NoError) throw std::runtime_error("Wallet aliases could not be read");
    if (request.kind == Kind::Software && request.encrypt) {
        auto passphrase = secretinput::Materialize(request.passphrase), confirmation = secretinput::Materialize(request.confirmation);
        info.credentials_present = !passphrase.empty(); info.credentials_match = passphrase == confirmation;
        QmlUtil::ClearSecureString(passphrase); QmlUtil::ClearSecureString(confirmation);
    }
    return info;
}
Decision Validate(const Request& request, const ValidationInfo& info)
{
    Decision result; result.name = request.legacy_normalize ? request.submitted_name.trimmed() : request.submitted_name;
    if (const auto error = walletidentity::CreationError(result.name); !error.isEmpty()) { result.error = Error("InvalidName", error, "name"); return result; }
    const auto candidate = result.name.normalized(QString::NormalizationForm_C);
    for (const auto& [id, alias] : info.existing) {
        if (id.normalized(QString::NormalizationForm_C).compare(candidate, Qt::CaseInsensitive) == 0 || (!alias.isEmpty() && alias.normalized(QString::NormalizationForm_C).compare(candidate, Qt::CaseInsensitive) == 0)) {
            result.error = Error("NameConflict", Text("A wallet with this name already exists"), "name"); return result;
        }
    }
    if (request.kind == Kind::Software && request.encrypt && (!info.credentials_present || !info.credentials_match)) {
        result.error = Error("CredentialsMismatch", Text("Enter matching nonempty passwords."), "credentials"); return result;
    }
    if (request.kind == Kind::WatchOnly) {
        const auto parsed = WatchOnlyRequests(request);
        if (!parsed) { result.error = Error("InvalidPublicKey", QString::fromStdString(util::ErrorString(parsed).original), "extendedPublicKey"); return result; }
    }
    if (request.kind == Kind::ExternalSigner) {
        const auto& signer = request.signer; QString error;
        if (!info.signer_current) error = Text("The signer configuration changed. Check the connected signer again.");
        else if (signer.pending) error = Text("Wait for the external signer check to finish.");
        else if (!signer.configured) error = Text("Set an external signer path in Wallet settings first.");
        else if (!signer.error.isEmpty()) error = signer.error;
        else if (signer.count == 0) error = Text("Connect an external signer and try again.");
        else if (signer.count != 1) error = Text("More than one external signer was found. Connect only one device.");
        else if (!request.signer_id.isEmpty() && request.signer_id != (signer.id.isEmpty() ? signer.name : signer.id)) error = Text("The selected signer changed. Choose the connected signer again.");
        if (!error.isEmpty()) { result.error = Error("SignerUnavailable", error, "selectedSignerId"); return result; }
    }
    result.wallet_directory = info.wallet_directory;
    if (!info.wallet_directory.isEmpty()) result.recovery_path = QDir(info.wallet_directory).filePath(result.name);
    result.flags = wallet::WALLET_FLAG_DESCRIPTORS;
    if (request.kind != Kind::Software) result.flags |= wallet::WALLET_FLAG_DISABLE_PRIVATE_KEYS;
    if (request.kind == Kind::WatchOnly) result.flags |= wallet::WALLET_FLAG_BLANK_WALLET;
    if (request.kind == Kind::ExternalSigner) result.flags |= wallet::WALLET_FLAG_EXTERNAL_SIGNER;
    return result;
}
NativeResult Create(interfaces::Node& node, const Request& request, const Decision& decision,
                    std::unique_ptr<interfaces::Wallet>& created_wallet, const HistoryStart& history_start)
{
    NativeResult result; result.name = decision.name; result.recovery_path = decision.recovery_path; SecureString passphrase;
    try {
        if (request.kind == Kind::ExternalSigner && request.signer.version && (request.signer.accepted_version == 0 || request.signer.version->load() != request.signer.accepted_version)) {
            result.error = Text("The signer configuration changed. No wallet was created."); return result;
        }
        if (request.kind == Kind::Software && request.encrypt) passphrase = secretinput::Materialize(request.passphrase);
        // Checked before the wallet file exists, so another date can be tried with the same name.
        if (const auto pruned = PrunedImportError(history_start, request); !pruned.isEmpty()) { result.error = pruned; return result; }
        std::vector<bilingual_str> warnings;
        result.effect_started = true;
        auto wallet = node.walletLoader().createWallet(decision.name.toStdString(), passphrase, decision.flags, warnings);
        QmlUtil::ClearSecureString(passphrase); result.warnings = JoinWarnings(warnings);
        if (!wallet) {
            result.error = QString::fromStdString(util::ErrorString(wallet).translated);
            // A reported failure is a known call outcome, not proof that no
            // storage artifact exists. Inspect only the public directory/path.
            if (!result.recovery_path.isEmpty()) {
                result.created = QFileInfo::exists(result.recovery_path);
                result.incomplete = result.created;
            }
            return result;
        }
        result.created = true; created_wallet = std::move(*wallet);
        try {
            result.name = walletidentity::Canonical(QString::fromStdString(created_wallet->getWalletName()), decision.wallet_directory);
            if (!decision.wallet_directory.isEmpty()) result.recovery_path = QDir(decision.wallet_directory).filePath(result.name);
            result.key_scheme = request.kind == Kind::ExternalSigner ? Text("External signer") : request.kind == Kind::WatchOnly ? Text("Watch-only") : Text("Software wallet");
        } catch (...) { result.incomplete = true; result.error = Text("The wallet was created, but its metadata could not be read. Check the wallet directory before retrying."); }
    } catch (...) {
        QmlUtil::ClearSecureString(passphrase); result.uncertain = result.effect_started;
        result.error = result.effect_started ? Text("The wallet may not have been created. Check the wallet directory before trying again.") : Text("The password could not be used. No wallet was created.");
    }
    if (result.error.isEmpty() && !result.created) result.error = Text("Wallet creation failed.");
    return result;
}
namespace {
util::Result<WatchOnlyImport> ParseRequest(const Request& request)
{
    if (request.extended_public_key.size() > MAX_WATCH_ONLY_IMPORT) return util::Error{Untranslated(Text("This import is too long.").toStdString())};
    auto parsed = ParseWatchOnly(request.extended_public_key, request.address_type);
    // A key that does not say its type imports as SegWit unless one is chosen.
    if (parsed.error.isEmpty() && parsed.needs_address_type && parsed.requests.empty()) parsed = ParseWatchOnly(request.extended_public_key, QStringLiteral("bech32"));
    if (parsed.kind == WatchOnlyImport::Kind::Empty) return util::Error{Untranslated(Text("Enter descriptors, or an extended public key (xpub).").toStdString())};
    if (!parsed.error.isEmpty()) return util::Error{Untranslated(parsed.error.toStdString())};
    if (parsed.requests.empty()) return util::Error{Untranslated(Text("Choose the address type of this key.").toStdString())};
    return parsed;
}
} // namespace

util::Result<std::vector<wallet::ImportDescriptorRequest>> WatchOnlyRequests(const Request& request)
{
    auto parsed = ParseRequest(request);
    if (!parsed) return util::Error{util::ErrorString(parsed)};
    // Undated descriptors take the chosen creation time; without one they
    // start now, as the wallet treats an unset timestamp.
    if (request.birth_time >= 0) for (const auto index : parsed->undated) parsed->requests[index].timestamp = request.birth_time;
    return std::move(parsed->requests);
}
namespace {
// The lowest height from which the node has every block up to the tip, or
// nullopt when it has them all. A pruned node dropped the older ones, and an
// assumeutxo node may not have them yet. Ported from #1144.
std::optional<int> FirstStoredHeight(interfaces::Chain& chain)
{
    // Like the wallet's check at load, only walk the blocks when some can be missing.
    if (!chain.havePruned() && !chain.hasAssumedValidChain()) return std::nullopt;
    const std::optional<int> tip{chain.getHeight()};
    if (!tip) return std::nullopt;
    int height{*tip};
    while (height > 0 && chain.haveBlockOnDisk(height - 1)) --height;
    if (height == 0) return std::nullopt;
    return height;
}
} // namespace

HistoryStart ChainHistoryStart(interfaces::Chain& chain)
{
    return [&chain]() -> std::optional<int64_t> {
        const std::optional<int> first{FirstStoredHeight(chain)};
        int64_t max_time{0};
        if (!first || !chain.findBlock(chain.getBlockHash(*first - 1), interfaces::FoundBlock().maxTime(max_time))) return std::nullopt;
        // The rescan starts at the first block whose maximum time reaches the birth time, less the window.
        return max_time + TIMESTAMP_WINDOW + 1;
    };
}
QString PrunedImportError(const HistoryStart& history_start, const Request& request)
{
    if (request.kind != Kind::WatchOnly) return {};
    const auto parsed = ParseRequest(request);
    if (!parsed) return {};
    // Only undated requests take the chosen date, so a dated one can need pruned blocks whatever the date.
    std::optional<int64_t> oldest_dated;
    for (size_t i = 0; i < parsed->requests.size(); ++i) {
        const auto& time = parsed->requests[i].timestamp;
        if (time && std::ranges::find(parsed->undated, i) == parsed->undated.end()) oldest_dated = std::min(oldest_dated.value_or(*time), *time);
    }
    // The chosen date applies only to undated requests.
    const bool chosen_date{!parsed->undated.empty() && request.birth_time >= 0};
    if ((!oldest_dated && !chosen_date) || !history_start) return {};
    try {
        const std::optional<int64_t> start{history_start()};
        if (!start) return {};
        if (oldest_dated && *oldest_dated < *start) {
            return Text("This node doesn't have the blocks from when these descriptors were created, so it can't find their older transactions. Import them on a node that has all blocks.");
        }
        if (chosen_date && request.birth_time < *start) {
            return Text("This node doesn't have the blocks from when this wallet was created, so it can't find the older transactions. Choose a later date, or import it on a node that has all blocks.");
        }
    } catch (...) {}
    return {};
}
QString Setup(interfaces::Wallet& wallet, const Request& request, const SetupProgress& progress)
{
    if (request.kind != Kind::WatchOnly) return {};
    auto descriptors = WatchOnlyRequests(request);
    if (!descriptors) return QString::fromStdString(util::ErrorString(descriptors).original);
    std::vector<wallet::ImportResult> results;
    {
        // Cooperative rescan cancellation contract: Core's ShowProgress runs
        // synchronously on the owning strand's thread, polls the shared atomic
        // cancel flag, and calls wallet.abortRescan() directly on that strand
        // (never routed through control). Polling from ShowProgress is required
        // because ChainScanner::TryReserve clears an earlier abort flag.
        const auto should_cancel = [&] {
            return (progress.cancel_flag && progress.cancel_flag->load()) ||
                (progress.cancelled && progress.cancelled());
        };
        const auto handler = wallet.handleShowProgress([&](const std::string&, int percent) {
            if (should_cancel()) wallet.abortRescan();
            if (progress.report) progress.report(percent < 100 ? percent : -1);
        });
        results = wallet.importDescriptors(*descriptors);
    }
    for (const auto& result : results) if (result.has_error()) {
        const auto& message = result.error->wallet_error.message;
        return QString::fromStdString(message.translated.empty() ? message.original : message.translated);
    }
    return results.size() == descriptors->size() ? QString{} : Text("Failed to import descriptors into watch-only wallet.");
}
Backend::~Backend()
{
    std::visit([](auto& source) { source.reset(); }, wallet);
    notification.reset();
    deferred_watch.reset();
    if (release) release->release();
}

interfaces::Wallet* Backend::get() const
{
    return std::visit([](const auto& source) { return source.get(); }, wallet);
}

walletopening::Source Backend::take(std::unique_ptr<interfaces::Handler>& handler)
{
    if (notification) return notification->take(handler);
    if (get()) transferred = true;
    return std::exchange(wallet, {});
}
Service::Service(Services services, Request request, Notify notify, std::shared_ptr<walletloading::Release> release, std::shared_ptr<walletloading::LoadWatcher> load_watcher)
    : m_services(std::move(services)), m_request(std::move(request)), m_notify(std::move(notify)), m_release(std::move(release)), m_load_watcher(std::move(load_watcher)) { m_snapshot.target_id = m_request.submitted_name; }
Service::~Service()
{
    if (!m_backend_retained && m_release) m_release->release();
    if (!m_started || m_detached.load()) { m_services.creation_guard->releaseName(m_request.id); m_services.creation_guard->uiUpdated(m_request.id); }
}
std::shared_ptr<Service> Service::Make(Services services, Request request, Notify notify, std::shared_ptr<walletloading::Release> release, std::shared_ptr<walletloading::LoadWatcher> load_watcher)
{
    return services.deleteOffGui<Service>([&] {
        return std::unique_ptr<Service>{new Service(std::move(services), std::move(request), std::move(notify),
            std::move(release), std::move(load_watcher))};
    });
}
Snapshot Service::snapshot() const { std::lock_guard lock{m_mutex}; return m_snapshot; }
QString Service::errorText() const { std::lock_guard lock{m_mutex}; return m_actual.error.isEmpty() ? m_snapshot.error.message : m_actual.error; }
walletopening::NativeEvents Service::watcherForLoad() const { std::lock_guard lock{m_mutex}; return m_actual.native_events; }
QString Service::warningText() const { std::lock_guard lock{m_mutex}; return m_actual.warnings; }
walletloading::TakeWallet Service::walletForLoad() const
{
    std::lock_guard lock{m_mutex};
    if (!m_backend || !m_backend->canPublish()) return {};
    return [self = shared_from_this(), backend = m_backend](auto& handler) {
        std::lock_guard lock{self->m_mutex};
        return backend->take(handler);
    };
}
void Service::notify() { if (!m_detached.load()) try { m_notify(); } catch (...) {} }
void Service::update(Phase phase) { { std::lock_guard lock{m_mutex}; m_snapshot.phase = phase; m_snapshot.progress = -1; ++m_snapshot.revision; } notify(); }
void Service::progress(int percent)
{
    { std::lock_guard lock{m_mutex}; if (m_snapshot.progress == percent || m_snapshot.phase != Phase::SettingUp) return; m_snapshot.progress = percent; ++m_snapshot.revision; }
    notify();
}
void Service::start()
{
    if (std::exchange(m_started, true)) return;
    m_keep_alive = shared_from_this(); update(Phase::Validating);
    const auto weak = weak_from_this();
    const auto started = m_services.run([self = shared_from_this()] {
        if ((self->m_services.shutdown && self->m_services.shutdown->load()) || self->m_cancelled->load()) throw execution::NotStarted{execution::NotStarted::Cause::Cancelled};
        return ReadInfo(*self->m_services.node, self->m_request, self->m_services.open_names);
    }, [weak](ValidationInfo info) {
        if (const auto owner = weak.lock()) owner->infoReady(std::move(info));
    }, [weak](std::exception_ptr) {
        if (const auto owner = weak.lock()) owner->infoReady(std::nullopt);
    });
    if (!started) complete(Phase::Rejected, Error("TransportRejected", Text("Wallet creation could not start. No wallet was created.")));
}
void Service::infoReady(std::optional<ValidationInfo> value)
{
    if (m_cancelled->load() || (m_services.shutdown && m_services.shutdown->load())) { complete(Phase::Cancelled); return; }
    if (!value) { complete(Phase::Failed, Error("ValidationUnavailable", Text("Wallet details could not be checked. No wallet was created."))); return; }
    if (!m_services.initialized || !m_services.initialized->load()) { complete(Phase::Failed, Error("Unavailable", Text("Wallets are still loading. Try again in a moment."))); return; }
    m_decision = Validate(m_request, *value);
    { std::lock_guard lock{m_mutex}; m_snapshot.target_id = m_decision.name; }
    if (!m_decision.error.empty()) { complete(Phase::Failed, m_decision.error); return; }
    if (!m_services.creation_guard->reserveName(m_request.id, m_decision.name)) { complete(Phase::Rejected, Error("Busy", Text("Wait for the current wallet operation to finish."))); return; }
    prepareUpdate(m_release);
}
void Service::prepareUpdate(std::shared_ptr<walletloading::Release> release)
{
    const auto self = shared_from_this();
    const auto started = m_services.post(execution::WorkerKind::Control, [self, release = std::move(release)] {
        if (!release) { self->complete(Phase::Rejected, Error("LoadUnavailable", Text("Wallet creation could not start. No wallet was created."))); return; }
        if (self->m_cancelled->load() || self->m_detached.load() || (self->m_services.shutdown && self->m_services.shutdown->load())) { release->release(); self->complete(Phase::Cancelled); return; }
        auto retained_backend = self->m_services.deleteOffGui<Backend>([release] { auto value = std::make_unique<Backend>(); value->release = release; return value; });
        if (!retained_backend) { release->release(); self->complete(Phase::Rejected, Error("TransportRejected", Text("Wallet creation could not start. No wallet was created."))); return; }
        { std::lock_guard lock{self->m_mutex}; self->m_snapshot.update_requested = false; }
        self->update(Phase::Creating);
        const auto weak = self->weak_from_this();
        const auto backend = retained_backend;
        { std::lock_guard lock{self->m_mutex}; self->m_backend = std::move(retained_backend); self->m_backend_retained = true; }
        const auto started = self->m_services.run([self, backend] {
            if (self->m_cancelled->load()) throw execution::NotStarted{execution::NotStarted::Cause::Cancelled};
            std::unique_ptr<interfaces::Wallet> wallet;
            auto result = Create(*self->m_services.node, self->m_request, self->m_decision, wallet, self->m_services.history_start);
            backend->wallet = std::move(wallet);
            if (result.created && self->m_load_watcher) {
                try {
                    auto observed = self->m_load_watcher->find(result.name, [directory = self->m_decision.wallet_directory](interfaces::Wallet& wallet) { return walletidentity::Canonical(QString::fromStdString(wallet.getWalletName()), directory); });
                    backend->deferred_watch = std::move(observed.wallet);
                    result.native_events = std::move(observed.events);
                }
                catch (...) { self->m_load_watcher->fail(); }
                if (self->m_load_watcher->failed()) { result.incomplete = true; result.error = Text("Wallet storage was created, but its status could not be checked. Check the wallet directory before retrying."); }
            }
            return result;
        }, [weak](NativeResult result) {
            if (const auto owner = weak.lock()) owner->created(std::move(result), {});
        }, [weak](std::exception_ptr error) {
            if (const auto owner = weak.lock()) owner->created(std::nullopt, std::move(error));
        });
        if (!started) self->complete(Phase::Rejected, Error("TransportRejected", Text("Wallet creation could not start. No wallet was created.")));
    });
    if (!started) complete(Phase::Rejected, Error("TransportRejected", Text("Wallet creation could not start. No wallet was created.")));
}
void Service::created(std::optional<NativeResult> value, std::exception_ptr error)
{
    if (!value) {
        bool cancelled{false}; try { if (error) std::rethrow_exception(error); } catch (const execution::NotStarted&) { cancelled = true; } catch (...) {}
        complete(cancelled ? Phase::Cancelled : Phase::Uncertain, cancelled ? WalletLifecycleOperationError{} : Error("OutcomeUnknown", Text("The wallet may not have been created. Check the wallet directory before trying again."))); return;
    }
    { std::lock_guard lock{m_mutex}; m_actual = std::move(*value); m_native_created = m_actual.created; }
    if (!m_native_created || m_actual.uncertain || m_actual.incomplete) {
        complete(m_actual.uncertain ? Phase::Uncertain : m_actual.created ? Phase::Partial : Phase::Failed, Error("CoreCreateFailed", m_actual.error.left(1024), "", Text("Check the wallet directory before retrying."))); return;
    }
    if (m_request.kind != Kind::WatchOnly) { readyToPublish(); return; }
    update(Phase::SettingUp);
    const auto weak = weak_from_this();
    std::shared_ptr<Backend> backend;
    { std::lock_guard lock{m_mutex}; backend = m_backend; }
    const auto started = m_services.run([self = shared_from_this(), backend] {
        QString error;
        const std::weak_ptr<Service> weak_self{self};
        const SetupProgress progress{
            [weak_self](int percent) { if (const auto owner = weak_self.lock()) owner->progress(percent); },
            [shutdown = self->m_services.shutdown] { return shutdown && shutdown->load(); },
            self->m_cancelled};
        try { error = Setup(*backend->get(), self->m_request, progress); }
        catch (...) { error = Text("The wallet file was created, but its keys may not have been set up. Check the wallet directory before trying again."); }
        // A cancel stops the rescan, which then reports an error. A cancel
        // after the rescan ended leaves a complete wallet.
        if (!error.isEmpty() && self->m_cancelled->load()) self->m_setup_cancelled = true;
        if (!error.isEmpty()) try { backend->get()->remove(); } catch (...) { error += QLatin1Char('\n') + Text("The incomplete wallet could not be unloaded."); }
        return error;
    }, [weak](QString error) {
        if (const auto owner = weak.lock()) owner->setupReady(std::move(error));
    }, [weak](std::exception_ptr) {
        if (const auto owner = weak.lock()) owner->setupReady(std::nullopt);
    });
    if (!started) { { std::lock_guard lock{m_mutex}; m_actual.incomplete = true; } complete(Phase::Partial, Error("SetupNotQueued", Text("The wallet file was created, but its setup could not start."), "", Text("Keep the created wallet file; do not repeat creation."))); }
}
void Service::setupReady(std::optional<QString> value)
{
    const auto error = value ? *value : Text("The wallet file was created, but its setup may not have finished.");
    if (!error.isEmpty() && m_setup_cancelled.load()) {
        // Wallet files are not deleted here: the wallet is unloaded and its
        // file kept, as for any setup that did not finish.
        { std::lock_guard lock{m_mutex}; m_actual.error = error; m_actual.incomplete = true; }
        complete(Phase::Partial, Error("ImportCancelled", Text("The import was cancelled before it found all of this wallet's transactions. The wallet file was kept."), "",
            Text("Delete the wallet file to use its name again, or import the wallet again under another name.")));
        return;
    }
    if (!error.isEmpty()) { { std::lock_guard lock{m_mutex}; m_actual.error = error; m_actual.incomplete = true; } complete(Phase::Partial, Error("SetupIncomplete", error.left(1024), "", Text("Keep the created wallet file; do not repeat creation."))); return; }
    readyToPublish();
}
void Service::readyToPublish()
{
    if (m_detached.load() || (m_services.shutdown && m_services.shutdown->load())) { complete(Phase::Partial, Error("OperationClosed", Text("Wallet storage was created after the view closed."))); return; }
    { std::lock_guard lock{m_mutex}; m_update_awaited = true; m_snapshot.update_requested = true; }
    update(Phase::Opening);
}
void Service::updateConsumed(walletloading::Availability availability, QString error)
{
    const auto self = shared_from_this();
    const auto started = m_services.post(execution::WorkerKind::Control, [self, availability, error = std::move(error)] {
        if (!self->m_update_awaited) return;
        self->m_update_awaited = false;
        {
            std::lock_guard lock{self->m_mutex};
            // A failed GUI boundary may retain an Unavailable diagnostic even
            // after this exact Native opening was publicly unloaded. Its
            // backend is consumed, not a supported attachment-retry resource.
            const bool unloaded = self->m_actual.native_events.unloaded && self->m_actual.native_events.unloaded->load();
            if (availability != walletloading::Availability::Unavailable || unloaded) self->m_backend.reset();
        }
        if (availability == walletloading::Availability::Available) self->complete(Phase::Succeeded);
        else self->complete(Phase::Partial, Error("LoadUnavailable", error.isEmpty() ? Text("Wallet storage was created, but its view is unavailable.") : error, "", Text("Keep the created wallet file. Check this result or open that wallet later.")));
    });
    if (!started) complete(Phase::Partial, Error("WalletLoadUnavailable", Text("The wallet was created, but its result could not be shown.")));
}
void Service::complete(Phase phase, WalletLifecycleOperationError error)
{
    {
        std::lock_guard lock{m_mutex};
        m_snapshot.phase = phase; ++m_snapshot.revision; m_snapshot.update_requested = false; m_snapshot.progress = -1;
        m_snapshot.error = std::move(error); m_snapshot.outcome_known = phase != Phase::Uncertain;
        if (!m_actual.name.isEmpty()) m_snapshot.target_id = m_actual.name;
        m_snapshot.key_scheme = m_actual.key_scheme;
        m_snapshot.result.result_id = QString::number(m_request.id) + QStringLiteral(":result");
        m_snapshot.result.wallet_id = m_snapshot.target_id;
        if (phase == Phase::Uncertain) {
            m_snapshot.result.effect = WalletLifecycleOperationResult::PossibleEffect;
        } else if (m_actual.created) {
            if (phase == Phase::Succeeded) m_snapshot.result.effect = WalletLifecycleOperationResult::WalletCreated;
            else if (m_actual.incomplete) m_snapshot.result.effect = WalletLifecycleOperationResult::SetupIncomplete;
            else m_snapshot.result.effect = WalletLifecycleOperationResult::LoadUnavailable;
        } else {
            m_snapshot.result.effect = m_actual.effect_started ? WalletLifecycleOperationResult::PossibleEffect : WalletLifecycleOperationResult::NoEffect;
        }
        m_snapshot.result.outcome_known = m_snapshot.outcome_known;
        if (!m_actual.recovery_path.isEmpty()) m_snapshot.result.recovery_paths = {m_actual.recovery_path};
        if (!m_actual.warnings.isEmpty()) m_snapshot.result.warnings = {m_actual.warnings.left(1024)};
        m_snapshot.result.warnings_truncated = m_actual.warnings.size() > 1024;
        if (!m_actual.created || m_actual.incomplete) m_backend.reset();
    }
    if (!m_backend_retained && m_release) m_release->release();
    m_services.creation_guard->releaseName(m_request.id);
    if (m_detached.load()) m_services.creation_guard->uiUpdated(m_request.id);
    notify(); m_keep_alive.reset();
}
void Service::cancel() { m_cancelled->store(true); }
void Service::detach()
{
    m_detached = true;
    const auto frame = snapshot();
    if (frame.phase == Phase::Requested || frame.phase == Phase::Validating) m_cancelled->store(true);
    if (frame.phase == Phase::Opening || frame.update_requested) {
        const auto self = shared_from_this();
        (void)m_services.post(execution::WorkerKind::Control, [self] { if (self->m_native_created) self->complete(Phase::Partial, Error("OperationClosed", Text("Wallet storage was created after the view closed."))); else self->complete(Phase::Cancelled); });
    }
}
void Service::recheckLoad()
{
    { std::lock_guard lock{m_mutex}; if (m_rechecked || !m_backend || !m_backend->canPublish()) return; m_rechecked = true; } m_keep_alive = shared_from_this(); readyToPublish();
}
// Watch-only imports: an extended public key, descriptors one per line, or
// the JSON that listdescriptors prints. Ported from #1144's view-only import.
using wallet::ImportDescriptorRequest;

// As many keys as the wallet allows in one range.
constexpr int64_t MAX_RANGE_END{1'000'000};

namespace {

struct DescriptorCheck {
    QString error;
    std::string descriptor;
    std::vector<OutputType> types;
    size_t count{0};
    bool ranged{false};
    bool change_chain{false};
    WatchOnlyImport::Source source;
    //! One per path, without checksum and with h for hardened steps.
    std::vector<std::string> paths;
};

// A comma would mean more keys or a script tree.
const QRegularExpression SINGLE_KEY_SCRIPT{QStringLiteral(R"(^(pkh|wpkh|sh\(wpkh|tr)\([^,]*$)")};
const QRegularExpression CHANGE_CHAIN{QStringLiteral(R"(/1/\*\))")};
// The key inside the innermost script, with its origin if it has one.
const QRegularExpression SCRIPT_KEY{QStringLiteral(R"(\((\[[0-9a-fA-F]{8}[^\]]*\])?([^()\[\]/#,]+)(?=[/)]))")};

QString KeyLabel(const std::string& descriptor)
{
    const QRegularExpressionMatch match{SCRIPT_KEY.match(QString::fromStdString(descriptor))};
    return match.captured(1).isEmpty() ? match.captured(2) : match.captured(1);
}

QString KeyId(const std::string& descriptor)
{
    const QRegularExpressionMatch match{SCRIPT_KEY.match(QString::fromStdString(descriptor))};
    return match.captured(1) + match.captured(2);
}

// Parse derives public keys from private ones, which needs the signing
// context, so private keys are found before parsing.
bool HasPrivateKey(const std::string& descriptor)
{
    return std::ranges::any_of(util::SplitString(descriptor, "()[],/#<>;*'"), [](const std::string& token) {
        return DecodeExtKey(token).key.IsValid() || DecodeSecret(token).IsValid();
    });
}

DescriptorCheck CheckDescriptor(const std::string& descriptor)
{
    DescriptorCheck check;
    if (HasPrivateKey(descriptor)) {
        check.error = Text("This includes a private key. Use the public descriptor instead.");
        return check;
    }
    FlatSigningProvider keys;
    std::string error;
    const auto parsed{Parse(descriptor, keys, error, /*require_checksum=*/false)};
    if (parsed.empty()) {
        check.error = QString::fromStdString(error);
        return check;
    }
    if (!keys.keys.empty()) {
        check.error = Text("This includes a private key. Use the public descriptor instead.");
        return check;
    }
    // The wallet only splits two paths into receive and change. More would all be receive.
    if (parsed.size() > 2) {
        check.error = Text("Only two paths, like <0;1> for receive and change, can be imported from one descriptor.");
        return check;
    }
    for (const auto& desc : parsed) {
        std::set<CPubKey> pubkeys;
        std::set<CExtPubKey> ext_pubs;
        desc->GetPubKeys(pubkeys, ext_pubs);
        const std::optional<OutputType> type{desc->GetOutputType()};
        if (!type || pubkeys.size() + ext_pubs.size() != 1 ||
            !SINGLE_KEY_SCRIPT.match(QString::fromStdString(desc->ToString())).hasMatch()) {
            check.error = Text("Only single-key descriptors can be imported: pkh, wpkh, sh(wpkh), or tr without scripts.");
            return check;
        }
        if (std::ranges::find(check.types, *type) == check.types.end()) check.types.push_back(*type);
        std::string path{desc->ToString()};
        path = path.substr(0, path.find('#'));
        std::ranges::replace(path, '\'', 'h');
        check.paths.push_back(std::move(path));
        // The wallet derives the first address on import.
        FlatSigningProvider derived;
        std::vector<CScript> scripts;
        if (!desc->Expand(0, keys, scripts, derived)) {
            check.error = Text("This derives hardened keys after a public key, which needs the private key. Use the key from after the hardened steps.");
            return check;
        }
    }
    check.count = parsed.size();
    check.ranged = parsed.front()->IsRange();
    check.change_chain = parsed.size() == 1 &&
                         CHANGE_CHAIN.match(QString::fromStdString(parsed.front()->ToString())).hasMatch();
    check.source = {check.types.front(), KeyLabel(descriptor), KeyId(descriptor), check.ranged, parsed.size() > 1, check.change_chain};
    // The wallet's importer requires a checksum.
    check.descriptor = descriptor.find('#') == std::string::npos
        ? descriptor + "#" + GetDescriptorChecksum(descriptor)
        : descriptor;
    return check;
}

void AddTypes(WatchOnlyImport& result, const DescriptorCheck& check)
{
    for (const OutputType type : check.types) {
        if (std::ranges::find(result.output_types, type) == result.output_types.end()) {
            result.output_types.push_back(type);
        }
    }
    result.descriptor_count += check.count;
}

WatchOnlyImport Failed(WatchOnlyImport::Kind kind, const QString& error)
{
    WatchOnlyImport result;
    result.kind = kind;
    result.error = error;
    return result;
}

std::optional<std::pair<int64_t, int64_t>> ReadRange(const UniValue& value)
{
    if (value.isNum()) return std::pair<int64_t, int64_t>{0, value.getInt<int64_t>()};
    if (value.isArray() && value.size() == 2 && value[0].isNum() && value[1].isNum()) {
        return std::pair<int64_t, int64_t>{value[0].getInt<int64_t>(), value[1].getInt<int64_t>()};
    }
    return std::nullopt;
}

// What a wallet with this keypool size sets up for a request: the first index
// and one past the last, which tops up to next index plus the keypool.
std::pair<int64_t, int64_t> SetUpRange(const ImportDescriptorRequest& request, int64_t keypool)
{
    const int64_t start{request.range ? request.range->first : 0};
    const int64_t clamped_keypool{std::clamp<int64_t>(keypool, 1, MAX_RANGE_END)};
    const int64_t end{request.range ? std::min<int64_t>(request.range->second, MAX_RANGE_END) + 1 : clamped_keypool};
    const int64_t next{std::min<int64_t>(request.next_index.value_or(start), MAX_RANGE_END)};
    return {start, std::max(end, std::min<int64_t>(next, MAX_RANGE_END) + clamped_keypool)};
}

// The parser runs on a worker, never on the GUI thread.
int64_t KeypoolSize()
{
    return std::clamp<int64_t>(gArgs.GetIntArg("-keypool", wallet::DEFAULT_KEYPOOL_SIZE), 1, MAX_RANGE_END);
}

// The wallet derives each range's keys while it blocks and can't be cancelled.
bool TooManyKeys(const WatchOnlyImport& result, int64_t keypool)
{
    int64_t keys{0};
    for (size_t i = 0; i < result.requests.size(); ++i) {
        if (!result.sources[i].ranged) continue;
        keys += SetUpRange(result.requests[i], keypool).second * (result.sources[i].multipath ? 2 : 1);
        if (keys >= MAX_RANGE_END) return true;
    }
    return false;
}

bool GivesOutAddresses(const WatchOnlyImport& result)
{
    for (size_t i = 0; i < result.requests.size(); ++i) {
        const ImportDescriptorRequest& request{result.requests[i]};
        if (request.active && (result.sources[i].multipath || !request.internal.value_or(false))) return true;
    }
    return false;
}

WatchOnlyImport ParseJson(const std::string& text)
{
    using Kind = WatchOnlyImport::Kind;
    UniValue root;
    if (!root.read(text)) return Failed(Kind::DescriptorJson, Text("This is not valid JSON."));
    // listdescriptors wraps the list in an object.
    const UniValue& list{root.isObject() ? root.find_value("descriptors") : root};
    if (!list.isArray() || list.empty()) {
        return Failed(Kind::DescriptorJson, Text("Expected a list of descriptors, like the one listdescriptors prints."));
    }

    WatchOnlyImport result;
    result.kind = Kind::DescriptorJson;
    const int64_t keypool{KeypoolSize()};
    struct PathSettings {
        bool active;
        bool internal;
        //! What the wallet set up for the path, which a repeat must cover.
        std::pair<int64_t, int64_t> range;
    };
    std::map<std::string, PathSettings> path_settings;
    for (size_t i = 0; i < list.size(); ++i) {
        //: %1 is the position of a descriptor in a pasted list.
        const QString position{Text("Descriptor %1").arg(i + 1)};
        try {
            const UniValue& entry{list[i]};
            const UniValue& desc{entry.isObject() ? entry.find_value("desc") : NullUniValue};
            if (!desc.isStr()) return Failed(Kind::DescriptorJson, Text("%1 has no \"desc\" text.").arg(position));
            const DescriptorCheck check{CheckDescriptor(desc.get_str())};
            if (!check.error.isEmpty()) return Failed(Kind::DescriptorJson, QStringLiteral("%1: %2").arg(position, check.error));

            ImportDescriptorRequest request;
            request.descriptor = check.descriptor;
            const UniValue& timestamp{entry.find_value("timestamp")};
            if (timestamp.isNull()) {
                result.undated.push_back(result.requests.size());
            } else if (timestamp.isNum() && timestamp.getInt<int64_t>() >= 0) {
                request.timestamp = timestamp.getInt<int64_t>();
            } else if (!timestamp.isStr() || timestamp.get_str() != "now") {
                return Failed(Kind::DescriptorJson, Text("%1 has an invalid timestamp.").arg(position));
            }
            if (const UniValue& active{entry.find_value("active")}; !active.isNull()) request.active = active.get_bool();
            if (const UniValue& internal{entry.find_value("internal")}; !internal.isNull()) request.internal = internal.get_bool();
            if (const UniValue& label{entry.find_value("label")}; !label.isNull()) request.label = label.get_str();
            if (const UniValue& range{entry.find_value("range")}; !range.isNull()) {
                request.range = ReadRange(range);
                if (!request.range) return Failed(Kind::DescriptorJson, Text("%1 has an invalid range.").arg(position));
                if (const auto bounds{CheckDescriptorRangeBounds(request.range->first, request.range->second)}; !bounds) {
                    return Failed(Kind::DescriptorJson, QStringLiteral("%1: %2").arg(position, QString::fromStdString(bounds.error())));
                }
                // The wallet derives every key from index 0 to the end, while it blocks and can't be cancelled.
                if (request.range->second >= MAX_RANGE_END) {
                    //: %2 is the highest index that can be imported.
                    return Failed(Kind::DescriptorJson, Text("%1 has a range that ends after %2, which would take too long to set up.")
                                                            .arg(position).arg(MAX_RANGE_END - 1));
                }
            }
            const UniValue& next_index{entry.find_value("next_index")};
            const UniValue& next{next_index.isNull() ? entry.find_value("next") : next_index};
            if (!next.isNull()) request.next_index = next.getInt<int64_t>();

            // The same checks the wallet makes, before the wallet file is created.
            const bool multipath{check.count > 1};
            if (request.active && !check.ranged) {
                return Failed(Kind::DescriptorJson, Text("%1 is active, but only a ranged descriptor can be.").arg(position));
            }
            if (request.range && !check.ranged) {
                return Failed(Kind::DescriptorJson, Text("%1 has a range, but it is not ranged.").arg(position));
            }
            if (request.internal && multipath) {
                return Failed(Kind::DescriptorJson, Text("%1 has receive and change paths, so it can't also set \"internal\".").arg(position));
            }
            if (!request.label.empty() && (check.ranged || multipath || request.internal.value_or(false))) {
                return Failed(Kind::DescriptorJson, Text("%1 has a label, but only a single receive address can have one.").arg(position));
            }
            // Without a range, the wallet's keypool size bounds it, which isn't known here.
            if (request.next_index && !request.range) {
                return Failed(Kind::DescriptorJson, Text("%1 has a next index but no range.").arg(position));
            }
            if (check.ranged && request.next_index) {
                if (*request.next_index < request.range->first || *request.next_index > request.range->second) {
                    return Failed(Kind::DescriptorJson, Text("%1 has a next index outside its range.").arg(position));
                }
            }
            // The wallet applies a repeated descriptor again, so a later copy can turn off an earlier one.
            const std::pair<int64_t, int64_t> range{SetUpRange(request, keypool)};
            for (size_t p = 0; p < check.paths.size(); ++p) {
                const PathSettings settings{request.active, multipath ? p == 1 : request.internal.value_or(false), range};
                const auto [it, added]{path_settings.try_emplace(check.paths[p], settings)};
                if (added) continue;
                if (it->second.active != settings.active || it->second.internal != settings.internal) {
                    return Failed(Kind::DescriptorJson, Text("%1 repeats an earlier descriptor with other settings.").arg(position));
                }
                // The wallet rejects a repeat that leaves out keys already set up, but only after its rescan.
                const int64_t start{request.range ? request.range->first : 0};
                const int64_t end{request.range ? request.range->second + 1 : keypool};
                if (check.ranged && (start > it->second.range.first || end < it->second.range.second)) {
                    return Failed(Kind::DescriptorJson, Text("%1 repeats an earlier descriptor, but its range leaves out keys the earlier one set up.").arg(position));
                }
                it->second = settings;
            }

            result.requests.push_back(std::move(request));
            result.sources.push_back(check.source);
            AddTypes(result, check);
        } catch (const std::exception&) {
            return Failed(Kind::DescriptorJson, Text("%1 has a field of the wrong type.").arg(position));
        }
    }
    if (std::ranges::none_of(result.requests, &ImportDescriptorRequest::active)) {
        return Failed(Kind::DescriptorJson, Text("None of these descriptors is active, so the wallet could not give out addresses."));
    }
    if (!GivesOutAddresses(result)) {
        return Failed(Kind::DescriptorJson, Text("Only change descriptors are active, so the wallet could not give out addresses. Add the active receive descriptor too."));
    }
    if (TooManyKeys(result, keypool)) {
        //: %1 is the most keys an import can set up.
        return Failed(Kind::DescriptorJson, Text("These ranges add up to %1 keys or more, which would take too long to set up.").arg(MAX_RANGE_END));
    }
    return result;
}

WatchOnlyImport ParseLines(const QStringList& lines)
{
    using Kind = WatchOnlyImport::Kind;
    WatchOnlyImport result;
    result.kind = Kind::Descriptors;
    const qsizetype filled{std::ranges::count_if(lines, [](const QString& line) { return !line.trimmed().isEmpty(); })};
    for (qsizetype i = 0; i < lines.size(); ++i) {
        const QString line{lines[i].trimmed()};
        if (line.isEmpty()) continue;
        if (filled == 1 && !line.contains(QLatin1Char('('))) {
            return Failed(Kind::Descriptors, Text("Enter descriptors, or an extended public key (xpub)."));
        }
        const DescriptorCheck check{CheckDescriptor(line.toStdString())};
        if (!check.error.isEmpty()) {
            //: %1 is a line number, %2 explains what is wrong with that line.
            WatchOnlyImport failed{Failed(Kind::Descriptors, filled == 1 ? check.error : Text("Line %1: %2").arg(i + 1).arg(check.error))};
            failed.error_line = int(i);
            return failed;
        }
        ImportDescriptorRequest request;
        request.descriptor = check.descriptor;
        request.active = check.ranged;
        // A multipath descriptor sets receive and change itself.
        if (check.ranged && check.count == 1) request.internal = check.change_chain;
        result.undated.push_back(result.requests.size());
        result.requests.push_back(std::move(request));
        result.sources.push_back(check.source);
        AddTypes(result, check);
    }
    if (std::ranges::none_of(result.requests, &ImportDescriptorRequest::active)) {
        return Failed(Kind::Descriptors, Text("Add a ranged descriptor, one ending in /*, so the wallet can give out addresses."));
    }
    if (!GivesOutAddresses(result)) {
        return Failed(Kind::Descriptors, Text("These are all change descriptors, ending in /1/*. Add the receive one, ending in /0/*, so the wallet can give out addresses."));
    }
    if (TooManyKeys(result, KeypoolSize())) {
        //: %1 is the most keys an import can set up.
        return Failed(Kind::Descriptors, Text("These descriptors set up %1 keys or more, which would take too long.").arg(MAX_RANGE_END));
    }
    return result;
}

using KeyVersion = std::array<unsigned char, 4>;

struct KnownKeyVersion {
    KeyVersion version;
    //! Testnet, signet and regtest share these.
    bool test;
    bool is_private;
    bool multisig;
    std::optional<OutputType> type;
};

// BIP32 and SLIP-132 versions. The prefix of a ypub or zpub names its script type.
const std::array KNOWN_KEY_VERSIONS{
    KnownKeyVersion{{0x04, 0x88, 0xb2, 0x1e}, false, false, false, std::nullopt},             // xpub
    KnownKeyVersion{{0x04, 0x9d, 0x7c, 0xb2}, false, false, false, OutputType::P2SH_SEGWIT},  // ypub
    KnownKeyVersion{{0x04, 0xb2, 0x47, 0x46}, false, false, false, OutputType::BECH32},       // zpub
    KnownKeyVersion{{0x02, 0x95, 0xb4, 0x3f}, false, false, true, std::nullopt},              // Ypub
    KnownKeyVersion{{0x02, 0xaa, 0x7e, 0xd3}, false, false, true, std::nullopt},              // Zpub
    KnownKeyVersion{{0x04, 0x35, 0x87, 0xcf}, true, false, false, std::nullopt},              // tpub
    KnownKeyVersion{{0x04, 0x4a, 0x52, 0x62}, true, false, false, OutputType::P2SH_SEGWIT},   // upub
    KnownKeyVersion{{0x04, 0x5f, 0x1c, 0xf6}, true, false, false, OutputType::BECH32},        // vpub
    KnownKeyVersion{{0x02, 0x42, 0x89, 0xef}, true, false, true, std::nullopt},               // Upub
    KnownKeyVersion{{0x02, 0x57, 0x54, 0x83}, true, false, true, std::nullopt},               // Vpub
    KnownKeyVersion{{0x04, 0x88, 0xad, 0xe4}, false, true, false, std::nullopt},              // xprv
    KnownKeyVersion{{0x04, 0x9d, 0x78, 0x78}, false, true, false, std::nullopt},              // yprv
    KnownKeyVersion{{0x04, 0xb2, 0x43, 0x0c}, false, true, false, std::nullopt},              // zprv
    KnownKeyVersion{{0x02, 0x95, 0xb0, 0x05}, false, true, true, std::nullopt},               // Yprv
    KnownKeyVersion{{0x02, 0xaa, 0x7a, 0x99}, false, true, true, std::nullopt},               // Zprv
    KnownKeyVersion{{0x04, 0x35, 0x83, 0x94}, true, true, false, std::nullopt},               // tprv
    KnownKeyVersion{{0x04, 0x4a, 0x4e, 0x28}, true, true, false, std::nullopt},               // uprv
    KnownKeyVersion{{0x04, 0x5f, 0x18, 0xbc}, true, true, false, std::nullopt},               // vprv
    KnownKeyVersion{{0x02, 0x42, 0x85, 0xb5}, true, true, true, std::nullopt},                // Uprv
    KnownKeyVersion{{0x02, 0x57, 0x50, 0x48}, true, true, true, std::nullopt},                // Vprv
};

// [fingerprint/path]key, the key origin form wallets export.
const QRegularExpression KEY_ORIGIN{QStringLiteral(R"(^\[([0-9a-fA-F]{8})((?:/[0-9]+['hH]?)*)\]([1-9A-HJ-NP-Za-km-z]+)$)")};
const QRegularExpression ORIGIN_PURPOSE{QStringLiteral(R"(^/(44|49|84|86)['hH])")};
// BIP45 and BIP48 are multisig cosigner paths.
const QRegularExpression MULTISIG_PURPOSE{QStringLiteral(R"(^/(45|48)['hH])")};

struct ExtendedKey {
    bool recognized{false};
    QString error;
    //! The key with this network's xpub or tpub version.
    std::string key;
    std::optional<OutputType> type;
};

ExtendedKey ReadExtendedKey(const std::string& text)
{
    std::vector<unsigned char> data;
    if (!DecodeBase58Check(text, data, BIP32_EXTKEY_WITH_VERSION_SIZE) || data.size() != BIP32_EXTKEY_WITH_VERSION_SIZE) return {};
    const auto known{std::ranges::find_if(KNOWN_KEY_VERSIONS, [&](const KnownKeyVersion& known) {
        return std::equal(known.version.begin(), known.version.end(), data.begin());
    })};
    if (known == KNOWN_KEY_VERSIONS.end()) return {};

    ExtendedKey result;
    result.recognized = true;
    if (known->is_private) {
        result.error = Text("This is a private key. Enter the extended public key instead.");
        return result;
    }
    if (known->multisig) {
        result.error = Text("This key is from a multisig wallet. Only single-key wallets can be imported.");
        return result;
    }
    const std::vector<unsigned char>& prefix{Params().Base58Prefix(CChainParams::EXT_PUBLIC_KEY)};
    const KeyVersion& mainnet{KNOWN_KEY_VERSIONS.front().version};
    if (known->test == std::equal(mainnet.begin(), mainnet.end(), prefix.begin(), prefix.end())) {
        result.error = Text("This key is for a different network.");
        return result;
    }
    std::copy(prefix.begin(), prefix.end(), data.begin());
    result.key = EncodeBase58Check(data);
    if (!DecodeExtPubKey(result.key).pubkey.IsValid()) {
        result.error = Text("This extended public key is not valid.");
        return result;
    }
    result.type = known->type;
    return result;
}

std::optional<OutputType> PurposeType(const QString& path)
{
    const QRegularExpressionMatch match{ORIGIN_PURPOSE.match(path)};
    if (!match.hasMatch()) return std::nullopt;
    switch (match.captured(1).toInt()) {
    case 44: return OutputType::LEGACY;
    case 49: return OutputType::P2SH_SEGWIT;
    case 84: return OutputType::BECH32;
    case 86: return OutputType::BECH32M;
    }
    return std::nullopt;
}

QString WrapKey(OutputType type, const QString& key)
{
    switch (type) {
    case OutputType::LEGACY: return QStringLiteral("pkh(%1)").arg(key);
    case OutputType::P2SH_SEGWIT: return QStringLiteral("sh(wpkh(%1))").arg(key);
    case OutputType::BECH32: return QStringLiteral("wpkh(%1)").arg(key);
    case OutputType::BECH32M: return QStringLiteral("tr(%1)").arg(key);
    case OutputType::UNKNOWN: break;
    }
    return {};
}

WatchOnlyImport ParseExtendedKey(const ExtendedKey& key, const QString& origin, const QString& path, const QString& address_type)
{
    using Kind = WatchOnlyImport::Kind;
    if (!key.error.isEmpty()) return Failed(Kind::ExtendedKey, key.error);
    if (MULTISIG_PURPOSE.match(path).hasMatch()) {
        return Failed(Kind::ExtendedKey, Text("This key is from a multisig wallet. Only single-key wallets can be imported."));
    }
    // The key's prefix wins, then a BIP44, 49, 84 or 86 path.
    const std::optional<OutputType> path_type{PurposeType(path)};
    std::optional<OutputType> type{key.type ? key.type : path_type};
    const bool needs_address_type{!type};
    if (!type && !address_type.isEmpty()) {
        type = ParseOutputType(address_type.toStdString());
        if (!type || *type == OutputType::UNKNOWN) return Failed(Kind::ExtendedKey, Text("Choose a valid address type."));
    }
    WatchOnlyImport result;
    if (type) result = ParseLines({WrapKey(*type, origin + QString::fromStdString(key.key) + QStringLiteral("/<0;1>/*"))});
    result.kind = Kind::ExtendedKey;
    result.needs_address_type = needs_address_type;
    result.key_id = origin + QString::fromStdString(key.key);
    if (key.type && path_type && *key.type != *path_type) {
        //: %1 and %2 are address types, such as "Bech32 (SegWit)".
        result.warning = Text("The key's prefix says %1, but its origin path says %2. It is imported as %1. Check the wallet it came from.")
                             .arg(QmlUtil::OutputTypeLabel(*key.type), QmlUtil::OutputTypeLabel(*path_type));
    }
    return result;
}

} // namespace

WatchOnlyImport ParseWatchOnly(const QString& text, const QString& address_type)
{
    const QString trimmed{text.trimmed()};
    if (trimmed.isEmpty()) return {};

    const QRegularExpressionMatch origin{KEY_ORIGIN.match(trimmed)};
    const QString key_text{origin.hasMatch() ? origin.captured(3) : trimmed};
    if (const ExtendedKey key{ReadExtendedKey(key_text.toStdString())}; key.recognized) {
        const QString origin_text{origin.hasMatch() ? QStringLiteral("[%1%2]").arg(origin.captured(1), origin.captured(2)) : QString{}};
        return ParseExtendedKey(key, origin_text, origin.captured(2), address_type);
    }
    // Only a key fits after a key origin, so this is a mistyped key rather than JSON.
    if (origin.hasMatch()) {
        return Failed(WatchOnlyImport::Kind::ExtendedKey, Text("This extended public key is not valid."));
    }
    if (trimmed.startsWith(QLatin1Char('[')) || trimmed.startsWith(QLatin1Char('{'))) {
        return ParseJson(trimmed.toStdString());
    }
    return ParseLines(text.split(QLatin1Char('\n')));
}

WatchOnlySummary SummarizeWatchOnly(const WatchOnlyImport& parsed)
{
    using Kind = WatchOnlyImport::Kind;
    WatchOnlySummary result;
    result.kind = parsed.kind;
    if (parsed.kind == Kind::Empty) return result;
    if (!parsed.error.isEmpty()) {
        result.error = parsed.error;
        result.error_line = parsed.error_line;
        return result;
    }

    QStringList address_types;
    for (const OutputType type : parsed.output_types) address_types.append(QmlUtil::OutputTypeLabel(type));
    const int64_t now{QDateTime::currentSecsSinceEpoch()};
    std::optional<int64_t> created;
    // An address type has one active receive and one active change descriptor.
    // The wallet activates requests in order, so a later one replaces an earlier one.
    std::map<std::pair<OutputType, bool>, size_t> active_slots;
    for (size_t i = 0; i < parsed.requests.size(); ++i) {
        const ImportDescriptorRequest& request{parsed.requests[i]};
        if (!request.active) continue;
        const OutputType type{parsed.sources[i].type};
        if (parsed.sources[i].multipath) {
            active_slots[{type, false}] = i;
            active_slots[{type, true}] = i;
        } else {
            active_slots[{type, request.internal.value_or(false)}] = i;
        }
    }
    // listdescriptors leaves out "internal" for inactive descriptors, so their path tells.
    const auto is_change = [&](size_t i) {
        const ImportDescriptorRequest& request{parsed.requests[i]};
        return request.internal.value_or(!request.active && parsed.sources[i].change_path);
    };
    const auto branch_active = [&](size_t i, bool change) {
        const auto slot{active_slots.find({parsed.sources[i].type, change})};
        return slot != active_slots.end() && slot->second == i;
    };
    QString warning{parsed.warning};
    if (warning.isEmpty() && std::ranges::none_of(active_slots, [](const auto& slot) { return slot.first.second; })) {
        bool watches_change{false};
        for (size_t i = 0; i < parsed.requests.size(); ++i) watches_change |= parsed.sources[i].multipath || is_change(i);
        warning = watches_change
            ? Text("No change descriptor is active, so this wallet can't prepare a transaction that needs change.")
            : Text("Nothing here is for change addresses. Payments to the other wallet's change won't show, and this wallet can't prepare a transaction that needs change.");
    }

    // Receive and change of one key share a row, unless only one of them stays active.
    QVariantList rows;
    QStringList row_keys;
    for (size_t i = 0; i < parsed.requests.size(); ++i) {
        const ImportDescriptorRequest& request{parsed.requests[i]};
        const WatchOnlyImport::Source& source{parsed.sources[i]};
        std::optional<int64_t> time;
        // An unset timestamp here was "now".
        if (std::ranges::find(parsed.undated, i) == parsed.undated.end()) time = request.timestamp.value_or(now);
        if (time) created = std::min(created.value_or(*time), *time);

        const QString type{QmlUtil::OutputTypeLabel(source.type)};
        const std::vector<bool> branches{source.multipath ? std::vector<bool>{false, true} : std::vector<bool>{is_change(i)}};
        for (const bool change : branches) {
            const bool active{branch_active(i, change)};
            auto row_it{rows.begin()};
            for (; row_it != rows.end(); ++row_it) {
                const QVariantMap map{row_it->toMap()};
                if (map.value(QStringLiteral("addressType")) == type && row_keys[std::distance(rows.begin(), row_it)] == source.key_id &&
                    map.value(QStringLiteral("active")) == active && map.value(QStringLiteral("ranged")) == source.ranged) {
                    break;
                }
            }
            if (row_it == rows.end()) {
                row_keys.append(source.key_id);
                rows.append(QVariantMap{{QStringLiteral("addressType"), type},
                                        {QStringLiteral("key"), source.key},
                                        {QStringLiteral("receive"), false},
                                        {QStringLiteral("change"), false},
                                        {QStringLiteral("active"), active},
                                        {QStringLiteral("ranged"), source.ranged},
                                        {QStringLiteral("createdTime"), qlonglong(-1)}});
                row_it = std::prev(rows.end());
            }
            QVariantMap row{row_it->toMap()};
            row.insert(change ? QStringLiteral("change") : QStringLiteral("receive"), true);
            if (time) {
                const qlonglong row_time{row.value(QStringLiteral("createdTime")).toLongLong()};
                row.insert(QStringLiteral("createdTime"), row_time < 0 ? qlonglong(*time) : std::min(row_time, qlonglong(*time)));
            }
            *row_it = row;
        }
    }
    QStringList descriptors;
    for (const ImportDescriptorRequest& request : parsed.requests) descriptors.append(QString::fromStdString(request.descriptor));
    result.import_id = parsed.kind == Kind::ExtendedKey ? parsed.key_id : descriptors.join(QLatin1Char('\n'));
    result.valid = true;
    result.descriptor_count = int(parsed.descriptor_count);
    result.address_types = address_types;
    // A key waiting for its address type has no date either.
    result.needs_birth_date = !parsed.undated.empty() || (parsed.needs_address_type && parsed.requests.empty());
    result.created_time = created.value_or(-1);
    result.needs_address_type = parsed.needs_address_type;
    result.warning = warning;
    result.rows = rows;
    return result;
}

int64_t ResolveImportTimes(std::vector<ImportDescriptorRequest>& requests, int64_t now)
{
    int64_t oldest{now};
    for (ImportDescriptorRequest& request : requests) {
        request.timestamp = request.timestamp.value_or(now);
        oldest = std::min(oldest, *request.timestamp);
    }
    return oldest;
}

} // namespace walletcreation
