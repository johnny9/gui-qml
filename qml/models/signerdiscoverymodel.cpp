// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/signerdiscoverymodel.h>
#include <qml/executor.h>
#include <qml/guithread.h>
#include <QRegularExpression>
#include <QTimer>
#include <QUrl>
#include <stdexcept>
#include <utility>
namespace {
SignerDiscoveryError Error(const signerdiscovery::Result& result) { return {static_cast<SignerDiscoveryError::Code>(result.error), result.message}; }
static_assert(int(signerdiscovery::Error::Persistence) == SignerDiscoveryError::Persistence && int(signerdiscovery::Error::DeviceNotReady) == SignerDiscoveryError::DeviceNotReady);
}
SignerDiscoveryModel::Drain::~Drain() { if (notify) notify(); }
SignerDiscoveryModel::SignerDiscoveryModel(Services services, QObject* parent)
    : QAbstractListModel(parent), m_services(std::move(services)), m_bridge(guithread::MakeGuiObject())
{
    if (!m_services.executor) throw std::invalid_argument{"Signer discovery requires an executor"};
    auto& executor = *m_services.executor;
    m_discovery_queue = std::make_shared<execution::WorkerQueue>(
        executor.makeQueue(execution::Queue::Utility, execution::UtilityWorker::Signer));
    // Use the injected shared settings queue when provided (keeping settings.json
    // I/O off Queue::Priority); fall back to Priority for standalone unit tests.
    m_configuration_queue = m_services.configuration_queue
        ? m_services.configuration_queue
        : std::make_shared<execution::WorkerQueue>(executor.makeQueue(execution::Queue::Priority));
    if (!m_services.discovery_post) m_services.discovery_post = [bridge = m_bridge](auto work) { QMetaObject::invokeMethod(bridge.get(), std::move(work), Qt::QueuedConnection); };
    if (!m_services.configuration_post) m_services.configuration_post = m_services.discovery_post;
    m_services.discovery_post = guithread::ReliablePost(std::move(m_services.discovery_post));
    m_services.configuration_post = guithread::ReliablePost(std::move(m_services.configuration_post));
    if (!m_services.dispose) m_services.dispose = guithread::QueuedPost();
    m_services.dispose = guithread::ReliablePost(std::move(m_services.dispose));
    if (!m_services.arm) {
        auto* timer = new QTimer(this); timer->setSingleShot(true);
        m_services.arm = [timer](auto duration, auto callback) { timer->disconnect(); QObject::connect(timer, &QTimer::timeout, timer, std::move(callback)); timer->start(int(duration.count())); };
        m_services.stop = [timer] { timer->stop(); timer->disconnect(); };
    }
    const QPointer<SignerDiscoveryModel> observer{this};
    m_drain = std::make_shared<Drain>([observer, post = m_services.dispose] {
        post([observer] { if (observer) observer->finishDrain(); });
    });
    m_config_task = std::make_unique<execution::AsyncTask>(
        m_configuration_queue, std::function<void()>{}, m_services.configuration_post);
    m_save_task = std::make_unique<execution::AsyncTask>(
        m_configuration_queue, std::function<void()>{}, m_services.configuration_post);
    m_discover_task = std::make_unique<execution::AsyncTask>(
        m_discovery_queue, std::function<void()>{}, m_services.discovery_post);
}
SignerDiscoveryModel::~SignerDiscoveryModel() { close(); }
int SignerDiscoveryModel::rowCount(const QModelIndex& parent) const { return parent.isValid() ? 0 : int(m_devices.size()); }
QVariant SignerDiscoveryModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.parent().isValid() || index.row() < 0 || index.row() >= rowCount()) return {};
    const auto& device = m_devices[size_t(index.row())];
    switch (role) {
    case SignerIdRole: return device.id;
    case NameRole: return device.name;
    case FingerprintRole: return device.fingerprint;
    case AvailableRole: return m_fresh && device.available;
    default: return {};
    }
}
QHash<int, QByteArray> SignerDiscoveryModel::roleNames() const { return {{SignerIdRole, "signerId"}, {NameRole, "name"}, {FingerprintRole, "fingerprint"}, {AvailableRole, "available"}}; }
void SignerDiscoveryModel::editPath(const QString& text)
{
    if (m_closed) return;
    ++m_edit_revision; m_edited_by_user = true;
    // A file chosen in a dialog arrives as a URL; the path is what runs.
    const QUrl url{text.trimmed()};
    const QString path{url.isLocalFile() ? url.toLocalFile() : text};
    // Retain one invalid sentinel instead of accepting a truncated prefix.
    m_edited = path.left(32769);
    m_edit_error = text.size() > 32768 ? SignerDiscoveryError{SignerDiscoveryError::InvalidPath, tr("The signer command is too long.")} : SignerDiscoveryError{};
    const QPointer<SignerDiscoveryModel> guard{this};
    Q_EMIT editedChanged();
    if (guard && !m_closed) Q_EMIT changed();
}
void SignerDiscoveryModel::reject(QString command, SignerDiscoveryError error)
{
    m_edit_error = error;
    const QPointer<SignerDiscoveryModel> guard{this};
    Q_EMIT commandRejected(command, error);
    if (guard && !m_closed) Q_EMIT editedChanged();
}
void SignerDiscoveryModel::discardChanges()
{
    if (m_closed) return;
    ++m_edit_revision; m_edited = m_effective; m_edited_by_user = false; m_edit_error = {};
    const QPointer<SignerDiscoveryModel> guard{this};
    Q_EMIT editedChanged();
    if (guard && !m_closed) Q_EMIT changed();
}
void SignerDiscoveryModel::clear()
{
    if (m_closed || m_saving || m_pending) return;
    editPath({});
    if (canApply()) apply();
}
void SignerDiscoveryModel::loadConfiguration()
{
    if (m_closed || m_saving) return;
    m_config_task->replace(
        [ports = m_services.callbacks, drain = m_drain]() -> signerdiscovery::Result {
            if (!ports.configuration) return {{}, {}, signerdiscovery::Error::Unavailable, tr("The effective signer configuration is unavailable.")};
            return {ports.configuration(), {}, signerdiscovery::Error::None, {}};
        },
        [this](signerdiscovery::Result result) { onConfigurationLoaded(std::move(result)); },
        [](std::exception_ptr) {});
}
bool SignerDiscoveryModel::apply()
{
    if (!canApply() || m_edited.size() > 32768 || !m_services.callbacks.save) {
        reject(QStringLiteral("apply"), {m_closed ? SignerDiscoveryError::Closed : m_edited.size() > 32768 ? SignerDiscoveryError::InvalidPath : SignerDiscoveryError::Unavailable, tr("The signer configuration cannot be applied now.")}); return false;
    }
    m_config_task->discard();
    m_saving = true; m_fresh = false; m_save_edit_revision = m_edit_revision;
    m_last_save_persisted = false;
    m_version_gate->store(++m_gate_revision);
    const QPointer<SignerDiscoveryModel> observer{this};
    const bool started = m_save_task->tryRun(
        [save = m_services.callbacks.save, command = m_edited, drain = m_drain] { return save(command); },
        [this](signerdiscovery::Result result) { onSaved(std::move(result)); },
        [this](std::exception_ptr) { onSaveFailed(); });
    if (!started) {
        m_saving = false;
        m_fresh = m_read_fresh;
        reject(QStringLiteral("apply"), {SignerDiscoveryError::Rejected, tr("The signer setting could not be changed. Try again.")});
    }
    if (observer && !m_closed) Q_EMIT changed();
    return started;
}
void SignerDiscoveryModel::applyConfiguration(const signerdiscovery::Configuration& config)
{
    if (m_config_id != config.id) { m_read_fresh = false; m_fresh = false; }
    m_effective = config.command; m_config_id = config.id; m_editable = config.editable; m_source = config.source;
    m_configuration_known = !config.id.isEmpty();
    if (!m_edited_by_user) { m_edited = m_effective; Q_EMIT editedChanged(); }
}
void SignerDiscoveryModel::onConfigurationLoaded(signerdiscovery::Result result)
{
    if (m_closed) return;
    const QPointer<SignerDiscoveryModel> guard{this};
    if (result.error == signerdiscovery::Error::None && !m_saving) {
        applyConfiguration(result.configuration);
        if (!guard || m_closed) return;
    }
    Q_EMIT changed();
}
void SignerDiscoveryModel::onSaved(signerdiscovery::Result result)
{
    if (m_closed) return;
    m_saving = false;
    const QPointer<SignerDiscoveryModel> guard{this};
    m_last_save_persisted = result.persisted;
    if (result.configuration_known) { applyConfiguration(result.configuration); if (!guard || m_closed) return; }
    m_edit_error = Error(result);
    if (result.error == signerdiscovery::Error::None) {
        if (m_edit_revision == m_save_edit_revision) { m_edited = m_effective; m_edited_by_user = false; }
        Q_EMIT editedChanged(); if (!guard || m_closed) return;
        scheduleRefresh();
    } else {
        if (result.persisted) { m_save_unknown = true; m_unknown_run = m_discover_run; m_read_fresh = false; }
        m_fresh = m_read_fresh;
        Q_EMIT editedChanged();
    }
    if (guard && !m_closed) Q_EMIT changed();
}
void SignerDiscoveryModel::onSaveFailed()
{
    if (m_closed) return;
    m_saving = false;
    m_save_unknown = true;
    m_unknown_run = m_discover_run;
    m_read_fresh = false;
    const QPointer<SignerDiscoveryModel> guard{this};
    reject(QStringLiteral("apply"), {SignerDiscoveryError::OutcomeUnknown, tr("The signer setting may not have changed. Refresh before trying again.")});
    if (guard && !m_closed) Q_EMIT changed();
}
SignerDiscoveryModel::Status SignerDiscoveryModel::status() const
{
    if (m_pending || m_saving) return Checking;
    if (m_edited.trimmed().isEmpty() && m_effective.isEmpty()) return NotSet;
    // A result describes the path it ran with; an edit has none yet.
    if (m_edited != m_effective) return NotChecked;
    if (m_fresh) return m_devices.empty() ? NoDevice : m_devices.size() > 1 ? MultipleDevices : Ready;
    switch (m_error.code) {
    case SignerDiscoveryError::Unconfigured: return NotSet;
    case SignerDiscoveryError::DeviceNotReady: return DeviceNotReady;
    case SignerDiscoveryError::InvalidPath: case SignerDiscoveryError::Unavailable: case SignerDiscoveryError::Backend:
    case SignerDiscoveryError::InvalidResponse: case SignerDiscoveryError::Timeout: return NotResponding;
    default: return NotChecked;
    }
}
bool SignerDiscoveryModel::commandResponding() const
{
    const auto value = status();
    return value == NoDevice || value == DeviceNotReady || value == MultipleDevices || value == Ready;
}
void SignerDiscoveryModel::check()
{
    if (m_closed || m_saving) return;
    // A successful save checks the saved path; a failed one reports why.
    if (canApply()) { apply(); return; }
    refresh();
}
void SignerDiscoveryModel::refresh()
{
    if (m_closed || m_saving) { reject(QStringLiteral("refresh"), {m_closed ? SignerDiscoveryError::Closed : SignerDiscoveryError::Unavailable, tr("The signer check is unavailable while settings are being saved.")}); return; }
    scheduleRefresh();
}
void SignerDiscoveryModel::scheduleRefresh()
{
    const auto run_id = ++m_discover_run;
    m_timed_out = false;
    m_version_gate->store(++m_gate_revision);
    loadConfiguration();
    m_pending = true; m_fresh = false; m_read_fresh = false;
    m_phase = m_invocation ? ReadingWithPendingWork : Reading;
    m_error = {};
    auto timeout_flag = std::make_shared<std::atomic_bool>(false);
    m_active_timeout = timeout_flag;
    const bool accepted = m_discover_task->replace(
        [ports = m_services.callbacks, drain = m_drain, timeout_flag]() -> std::optional<signerdiscovery::Result> {
            if (timeout_flag->load(std::memory_order_acquire)) return std::nullopt;
            auto result = signerdiscovery::Discover(ports);
            signerdiscovery::ValidateResult(result);
            return result;
        },
        [this, run_id](std::optional<signerdiscovery::Result> result) { onDiscovered(run_id, std::move(result)); },
        [this, run_id](std::exception_ptr error) { onDiscoveryFailed(run_id, error); });
    if (!accepted) {
        m_pending = false;
        m_invocation = false;
        m_phase = Failed;
        m_error = {SignerDiscoveryError::Rejected, signerdiscovery::Text("The signer program could not start. Try again.")};
        Q_EMIT changed();
        return;
    }
    m_invocation = true;
    const QPointer<SignerDiscoveryModel> observer{this};
    m_services.arm(std::chrono::seconds{30}, [observer, run_id] {
        if (observer) observer->onDiscoveryTimeout(run_id);
    });
    Q_EMIT changed();
}
void SignerDiscoveryModel::onDiscoveryTimeout(quint64 run_id)
{
    if (m_closed || run_id != m_discover_run || !m_pending) return;
    m_timed_out = true;
    if (m_active_timeout) m_active_timeout->store(true, std::memory_order_release);
    m_pending = false;
    m_phase = Failed;
    m_fresh = false;
    m_read_fresh = false;
    m_error = {SignerDiscoveryError::Timeout, signerdiscovery::Text("The signer check timed out. The signer program is still running.")};
    Q_EMIT changed();
}
void SignerDiscoveryModel::onDiscoveryFailed(quint64 run_id, std::exception_ptr error)
{
    if (m_closed || run_id != m_discover_run) return;
    signerdiscovery::Result failure;
    try {
        if (error) std::rethrow_exception(error);
        failure = signerdiscovery::Failure(signerdiscovery::Error::Backend, signerdiscovery::Text("The signer check failed."));
    } catch (const execution::NotStarted&) {
        failure = signerdiscovery::Failure(signerdiscovery::Error::Rejected, signerdiscovery::Text("The signer program could not start. Try again."));
    } catch (...) {
        failure = signerdiscovery::Failure(signerdiscovery::Error::Backend, signerdiscovery::Text("The signer check failed."));
    }
    onDiscovered(run_id, std::move(failure));
}
void SignerDiscoveryModel::onDiscovered(quint64 run_id, std::optional<signerdiscovery::Result> maybe_result)
{
    if (m_closed || run_id != m_discover_run) return;
    m_invocation = false;
    m_pending = false;
    if (m_services.stop) m_services.stop();
    const QPointer<SignerDiscoveryModel> guard{this};
    signerdiscovery::Result result;
    if (!maybe_result || m_timed_out) {
        result = maybe_result ? std::move(*maybe_result) : signerdiscovery::Result{};
        result.error = signerdiscovery::Error::Timeout;
        result.message = maybe_result
            ? signerdiscovery::Text("The signer check exceeded its deadline. Check again to obtain a current result.")
            : signerdiscovery::Text("The signer check timed out before it started.");
        result.devices.clear();
    } else {
        result = std::move(*maybe_result);
    }
    if (maybe_result && result.configuration_known && !result.configuration.id.isEmpty()) {
        applyConfiguration(result.configuration);
        if (!guard || m_closed) return;
        if (run_id > m_unknown_run && m_save_unknown) {
            m_save_unknown = false; m_edit_error = {};
            Q_EMIT editedChanged(); if (!guard || m_closed) return;
        }
    }
    const bool success = result.error == signerdiscovery::Error::None;
    m_phase = success ? Current : Failed;
    m_read_fresh = success;
    m_fresh = m_read_fresh && !m_saving && !m_save_unknown;
    m_error = Error(result);
    if (m_fresh && result.devices.empty()) m_error = {SignerDiscoveryError::NoDevices, tr("No external signer is currently detected.")};
    else if (m_fresh && result.devices.size() > 1) m_error = {SignerDiscoveryError::MultipleDevices, tr("More than one external signer was found. Connect only one device.")};
    beginResetModel(); if (!guard) return;
    if (success) m_devices = result.devices;
    endResetModel(); if (!guard || m_closed) return;
    m_suggested = uniqueSignerName().trimmed(); m_suggested.replace(QRegularExpression{QStringLiteral("[^A-Za-z0-9_-]+")}, QStringLiteral("_"));
    if (m_suggested.isEmpty()) m_suggested = QStringLiteral("external_signer");
    Q_EMIT changed();
}
void SignerDiscoveryModel::close()
{
    if (std::exchange(m_closed, true)) return;
    m_version_gate->store(0);
    m_phase = Stopping; m_pending = false; m_saving = false; m_fresh = false;
    if (m_services.stop) m_services.stop();
    if (m_active_timeout) m_active_timeout->store(true, std::memory_order_release);
    if (m_discover_task) m_discover_task->close();
    if (m_config_task) m_config_task->close();
    if (m_save_task) m_save_task->close();
    m_drain.reset();
    Q_EMIT changed();
}
void SignerDiscoveryModel::finishDrain()
{
    if (!m_closed || m_drained) return;
    m_drained = true; m_phase = Stopped; m_invocation = false;
    const QPointer<SignerDiscoveryModel> guard{this};
    Q_EMIT changed(); if (guard) Q_EMIT shutdownFinished();
}
