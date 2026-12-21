// Copyright (c) 2022-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/settingsmodel.h>

#include <common/args.h>
#include <common/settings.h>
#include <univalue.h>
#include <common/system.h>
#include <interfaces/node.h>
#include <node/caches.h>
#include <node/chainstatemanager_args.h>
#include <qml/bitcoinunits.h>
#include <qml/core_settings.h>
#include <qml/datadir.h>
#include <qml/guiconstants.h>
#include <qml/legacy_settings_migration.h>
#include <qml/settingsparse.h>

#include <QDir>
#include <QFile>
#include <QFontDatabase>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QPointer>
#include <QScopeGuard>
#include <QSettings>
#include <QUrl>

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace {

constexpr const char* MONEY_FONT_EMBEDDED{"embedded"};
constexpr const char* MONEY_FONT_BEST_SYSTEM{"best_system"};

int NormalizeDisplayUnit(int display_unit)
{
    return display_unit >= 0 && display_unit <= 3 ? display_unit : 0;
}

bool IsThirdPartyTransactionUrlSchemeAllowed(const QUrl& url)
{
    const QString scheme = url.scheme().toLower();
    return scheme == QStringLiteral("http") || scheme == QStringLiteral("https");
}

QString SourceString(effectivesettings::Source source)
{
    switch (source) {
    case effectivesettings::Source::CommandLine: return QStringLiteral("command_line");
    case effectivesettings::Source::Startup: return QStringLiteral("startup");
    case effectivesettings::Source::Persistent: return QStringLiteral("settings_json");
    case effectivesettings::Source::Configuration: return QStringLiteral("bitcoin_conf");
    case effectivesettings::Source::Default: return QStringLiteral("default");
    }
    return QStringLiteral("default");
}

bool ProxyValueEnabled(const QString& value)
{
    return !value.isEmpty() && value != QStringLiteral("0");
}

QString NormalizedProxyComparison(const QString& value)
{
    return ProxyValueEnabled(value) ? value.trimmed() : QString{};
}

QString NormalizedOnionComparison(const QString& value)
{
    QString trimmed = value.trimmed();
    if (trimmed == QStringLiteral("0")) return QStringLiteral("0");
    return trimmed;
}

QString SaveGuiSetting(const QString& key, const QVariant& value)
{
    QSettings settings;
    const QVariant previous = settings.value(key);
    if (value.isValid()) settings.setValue(key, value);
    else settings.remove(key);
    settings.sync();
    if (settings.status() == QSettings::NoError) return {};
    if (previous.isValid()) settings.setValue(key, previous);
    else settings.remove(key);
    settings.sync();
    return QObject::tr("Unable to save application settings.");
}

QVariantMap StatusMapFromEffectiveField(const effectivesettings::Field& field, const QVariantMap& base_status)
{
    QVariantMap status = base_status;
    status.insert(QStringLiteral("canEdit"), field.editable);
    status.insert(QStringLiteral("source"), SourceString(field.source));
    status.insert(QStringLiteral("hasRwSetting"), field.has_override);
    status.insert(QStringLiteral("infoText"), field.information);
    return status;
}

int ClampToInt(int64_t value)
{
    return static_cast<int>(std::clamp<int64_t>(value, std::numeric_limits<int>::min(), std::numeric_limits<int>::max()));
}

} // namespace

struct SettingsModel::Snapshot {
    effectivesettings::Snapshot effective;
    QVariantMap statuses;
    preferences::WatchPaths watch;
    bool listen{true};
    bool natpmp{false};
    bool server{false};
    int64_t prune_target_mib{0};
    int64_t remembered_prune_mib{0};
    QString proxy_next_start;
    QString proxy_remembered;
    QString tor_next_start;
    QString tor_remembered;
    int dbcache{DEFAULT_KERNEL_CACHE / 1_MiB};
    int mempool{DEFAULT_MAX_MEMPOOL_SIZE_MB};
    int threads{DEFAULT_SCRIPTCHECK_THREADS};
    int min_threads{-1};
    // Running-process values from effective snapshot
    bool running_listen{true};
    bool running_server{false};
    int64_t running_prune_mib{0};
    QString running_proxy;
    QString running_tor;
    int running_dbcache{DEFAULT_KERNEL_CACHE / 1_MiB};
    int running_mempool{DEFAULT_MAX_MEMPOOL_SIZE_MB};
    int running_threads{DEFAULT_SCRIPTCHECK_THREADS};

    QString data_dir;
    QString default_data_dir;
    QString language;
    QStringList languages;
    int display_unit{0};
    QString transaction_urls;
    QString money_font{QString::fromLatin1(MONEY_FONT_EMBEDDED)};
    bool hide_amounts{false};
    QString core_error;
};

SettingsModel::Snapshot SettingsModel::readSnapshot(interfaces::Node& node, ArgsManager& args)
{
    Snapshot result;
    result.languages = buildAvailableLanguages();
    result.min_threads = -GetNumCores();
    result.statuses = QmlCoreSettings::BuildCoreSettingStatuses(args, QmlCoreSettings::CoreSettingNames());
    result.effective = effectivesettings::Read(args);

    if (result.effective.ready) {
        const auto get_field = [&](effectivesettings::Key key) -> const effectivesettings::Field* {
            return effectivesettings::Find(result.effective, key);
        };
        for (const auto& field : result.effective.fields) {
            const QString name = effectivesettings::Name(field.key);
            result.statuses.insert(name, StatusMapFromEffectiveField(field, result.statuses.value(name).toMap()));
        }
        if (const auto* f = get_field(effectivesettings::Key::Listen)) {
            result.listen = std::get<bool>(f->next_start);
            result.running_listen = std::get<bool>(f->effective);
        }
        if (const auto* f = get_field(effectivesettings::Key::Natpmp)) {
            result.natpmp = std::get<bool>(f->next_start);
        }
        if (const auto* f = get_field(effectivesettings::Key::Server)) {
            result.server = std::get<bool>(f->next_start);
            result.running_server = std::get<bool>(f->effective);
        }
        if (const auto* f = get_field(effectivesettings::Key::Prune)) {
            result.prune_target_mib = std::get<int64_t>(f->next_start);
            result.running_prune_mib = std::get<int64_t>(f->effective);
            if (f->remembered) result.remembered_prune_mib = std::get<int64_t>(*f->remembered);
        }
        if (const auto* f = get_field(effectivesettings::Key::Proxy)) {
            result.proxy_next_start = std::get<QString>(f->next_start);
            result.running_proxy = std::get<QString>(f->effective);
            if (f->remembered) result.proxy_remembered = std::get<QString>(*f->remembered);
        }
        if (const auto* f = get_field(effectivesettings::Key::Onion)) {
            result.tor_next_start = std::get<QString>(f->next_start);
            result.running_tor = std::get<QString>(f->effective);
            if (f->remembered) result.tor_remembered = std::get<QString>(*f->remembered);
        }
        if (const auto* f = get_field(effectivesettings::Key::Dbcache)) {
            result.dbcache = ClampToInt(std::get<int64_t>(f->next_start));
            result.running_dbcache = ClampToInt(std::get<int64_t>(f->effective));
        }
        if (const auto* f = get_field(effectivesettings::Key::Mempool)) {
            result.mempool = ClampToInt(std::get<int64_t>(f->next_start));
            result.running_mempool = ClampToInt(std::get<int64_t>(f->effective));
        }
        if (const auto* f = get_field(effectivesettings::Key::Threads)) {
            result.threads = ClampToInt(std::get<int64_t>(f->next_start));
            result.running_threads = ClampToInt(std::get<int64_t>(f->effective));
        }
    } else {
        result.core_error = result.effective.error;
        const auto fallback = QmlCoreSettings::LoadEffectiveValues(args);
        result.listen = fallback.listen;
        result.natpmp = fallback.natpmp;
        result.server = fallback.server;
        result.prune_target_mib = fallback.prune ? (fallback.prune_target_mib > 0 ? fallback.prune_target_mib : QmlCoreSettings::PruneGBToMiB(fallback.prune_size_gb)) : 0;
        result.proxy_next_start = fallback.proxy_enabled ? fallback.proxy_address : QString{};
        result.tor_next_start = fallback.tor_enabled ? fallback.tor_address : QString{};
        result.dbcache = ClampToInt(SettingTo<int64_t>(QmlCoreSettings::DisplaySettingValue(node, args, QStringLiteral("dbcache"))).value_or(node::GetDefaultDBCache() / 1_MiB));
        result.mempool = ClampToInt(SettingTo<int64_t>(QmlCoreSettings::DisplaySettingValue(node, args, QStringLiteral("maxmempool"))).value_or(DEFAULT_MAX_MEMPOOL_SIZE_MB));
        result.threads = ClampToInt(SettingTo<int64_t>(QmlCoreSettings::DisplaySettingValue(node, args, QStringLiteral("par"))).value_or(DEFAULT_SCRIPTCHECK_THREADS));
        result.running_listen = result.listen;
        result.running_server = result.server;
        result.running_prune_mib = result.prune_target_mib;
        result.running_proxy = result.proxy_next_start;
        result.running_tor = result.tor_next_start;
        result.running_dbcache = result.dbcache;
        result.running_mempool = result.mempool;
        result.running_threads = result.threads;
    }

    const QString gui_data_dir = QmlDataDir::ReadGuiDataDir();
    const QString active_data_dir = QString::fromStdString(args.GetDataDirBase().utf8string());
    result.default_data_dir = QmlDataDir::DefaultDataDirString();
    result.data_dir = !active_data_dir.isEmpty() &&
        (QmlDataDir::HasExplicitDataDirArg(args) || QmlDataDir::IsDefaultDataDir(gui_data_dir))
        ? active_data_dir : gui_data_dir;

    QSettings settings;
    settings.sync();
    result.watch = preferences::Paths(settings);
    result.language = QString::fromStdString(SettingToString(QmlCoreSettings::DisplaySettingValue(node, args, QStringLiteral("lang"))).value_or(""));
    const bool gui_language = result.language.isEmpty() && !QmlCoreSettings::IsCommandLineOverridden(args, QStringLiteral("lang"));
    if (gui_language) {
        result.language = settings.value(SettingsKeys::LANGUAGE,
            QmlLegacySettings::ReadLegacyGuiLanguage(QString::fromStdString(args.GetChainTypeString()))).toString();
    }
    const QString command_line_language = QString::fromStdString(args.GetArg("-lang", ""));
    if (!command_line_language.isEmpty()) result.language = command_line_language;

    const int fallback_unit = QmlLegacySettings::ReadLegacyGuiDisplayUnit(QString::fromStdString(args.GetChainTypeString()), 0);
    const auto stored_unit = settings.value(SettingsKeys::DISPLAY_UNIT, fallback_unit);
    bool unit_valid{false};
    const auto unit = stored_unit.toInt(&unit_valid);
    if (stored_unit.metaType().id() == QMetaType::Double && stored_unit.toDouble() != unit) unit_valid = false;
    result.display_unit = unit_valid ? NormalizeDisplayUnit(unit) : 0;
    if (settings.contains(SettingsKeys::DISPLAY_UNIT) && (!unit_valid || unit != result.display_unit)) {
        settings.setValue(SettingsKeys::DISPLAY_UNIT, result.display_unit);
        settings.sync();
    }
    if (gui_language && !result.languages.contains(result.language) && command_line_language.isEmpty()) {
        result.language.clear();
        if (settings.contains(SettingsKeys::LANGUAGE)) {
            settings.setValue(SettingsKeys::LANGUAGE, result.language);
            settings.sync();
        }
    }
    if (settings.status() != QSettings::NoError) {
        throw std::runtime_error("Display preferences could not be read or repaired.");
    }
    result.transaction_urls = settings.value(SettingsKeys::THIRD_PARTY_TRANSACTION_URLS, "").toString();
    result.money_font = settings.value(SettingsKeys::MONEY_FONT_CHOICE, MONEY_FONT_EMBEDDED).toString();
    if (result.money_font != MONEY_FONT_EMBEDDED && result.money_font != MONEY_FONT_BEST_SYSTEM) {
        result.money_font = MONEY_FONT_EMBEDDED;
    }
    result.hide_amounts = settings.value(SettingsKeys::HIDE_AMOUNTS, false).toBool();
    return result;
}

SettingsModel::SettingsModel(interfaces::Node& node, execution::Executor& executor, ArgsManager& args,
                             guithread::Post post, execution::Queue queue_kind,
                             std::shared_ptr<execution::WorkerQueue> settings_queue)
    : m_node{node}, m_args{args},
      m_post{guithread::ReliablePost(std::move(post))},
      m_queue{queue_kind},
      m_owns_core_queue{!settings_queue},
      m_core{settings_queue ? std::move(settings_queue) : std::make_shared<execution::WorkerQueue>(executor.makeQueue(queue_kind))},
      m_outcomes{std::make_shared<execution::OutcomeQueue>(
          std::make_shared<execution::WorkerQueue>(executor.makeQueue(execution::Queue::Utility)))}
{
    runCommand([](interfaces::Node&, ArgsManager&) { return QString{}; });
}

SettingsModel::~SettingsModel()
{
    close();
}

void SettingsModel::closeQueues(std::function<void()> drained)
{
    if (!std::exchange(m_queues_closing, true)) {
        if (m_owns_core_queue) m_core->close();
        m_core->whenDrained([outcomes = m_outcomes] { outcomes->close([] {}); });
    }
    if (drained) {
        m_outcomes->whenDrained([post = m_post, drained = std::move(drained)] { post(drained); });
    }
}

template <typename Work, typename Done, typename Failed>
bool SettingsModel::submitWork(Work work, Done done, Failed failed)
{
    if (m_queues_closing) {
        failed(std::make_exception_ptr(execution::NotStarted{execution::NotStarted::Cause::Transport}));
        return false;
    }
    const auto post = m_post;
    const QPointer<SettingsModel> observer{this};
    auto done_fn = std::make_shared<Done>(std::move(done));
    auto failed_fn = std::make_shared<Failed>(std::move(failed));
    auto task = execution::MakeTask(
        std::move(work),
        [post, observer, done_fn = std::move(done_fn)](auto result) mutable {
            auto value = std::make_shared<std::decay_t<decltype(result)>>(std::move(result));
            try {
                post([observer, done_fn = std::move(done_fn), value = std::move(value)]() mutable {
                    if (observer && !observer->m_stopping) (*done_fn)(std::move(*value));
                });
            } catch (...) {}
        },
        [post, observer, failed_fn](std::exception_ptr error) mutable {
            try {
                post([observer, failed_fn = std::move(failed_fn), error]() mutable {
                    if (observer && !observer->m_stopping) (*failed_fn)(error);
                });
            } catch (...) {}
        });
    const bool submitted = (m_owns_core_queue && m_queue == execution::Queue::Utility
        ? bool(m_outcomes->postUtility(std::move(task)))
        : bool(m_outcomes->post(*m_core, std::move(task))));
    if (!submitted) {
        const auto error = std::make_exception_ptr(execution::NotStarted{execution::NotStarted::Cause::Transport});
        try {
            post([observer, failed_fn = std::move(failed_fn), error]() mutable {
                if (observer && !observer->m_stopping) (*failed_fn)(error);
            });
        } catch (...) {}
    }
    return submitted;
}

void SettingsModel::close()
{
    if (std::exchange(m_stopping, true)) return;
    m_preference_watch.stop();
    m_pending = false;
    m_proxy_save_pending = false;
    closeQueues();
}

void SettingsModel::beginShutdown()
{
    if (std::exchange(m_shutdown_started, true)) return;
    const QPointer<SettingsModel> observer{this};
    close();
    if (!observer) return;
    closeQueues([observer] {
        if (observer) Q_EMIT observer->shutdownFinished();
    });
}

QString SettingsModel::settingsError() const
{
    if (m_error.isEmpty()) return m_status_error;
    if (m_status_error.isEmpty()) return m_error;
    return m_error + QLatin1Char('\n') + m_status_error;
}

void SettingsModel::setError(const QString& error)
{
    if (m_error == error) return;
    m_error = error;
    Q_EMIT settingsErrorChanged();
}

void SettingsModel::setStatusError(const QString& error)
{
    if (m_status_error == error) return;
    m_status_error = error;
    Q_EMIT settingsErrorChanged();
}

void SettingsModel::setPending(bool pending)
{
    if (m_pending == pending) return;
    m_pending = pending;
    Q_EMIT settingsPendingChanged();
}

void SettingsModel::setSectionError(CoreSection section, const QString& error)
{
    switch (section) {
    case CoreSection::Connection:
        if (m_connection_error != error) { m_connection_error = error; Q_EMIT connectionErrorChanged(); }
        break;
    case CoreSection::Storage:
        if (m_storage_error != error) { m_storage_error = error; Q_EMIT storageErrorChanged(); }
        break;
    case CoreSection::Proxy:
        if (m_proxy_save_error != error) { m_proxy_save_error = error; Q_EMIT proxySaveChanged(); }
        break;
    case CoreSection::Mempool:
        if (m_mempool_error != error) { m_mempool_error = error; Q_EMIT mempoolErrorChanged(); }
        break;
    case CoreSection::Dbcache:
        if (m_dbcache_error != error) { m_dbcache_error = error; Q_EMIT developerErrorChanged(); }
        break;
    case CoreSection::Threads:
        if (m_script_threads_error != error) { m_script_threads_error = error; Q_EMIT developerErrorChanged(); }
        break;
    }
}

void SettingsModel::setUnpruneConfirmationRequired(bool required)
{
    if (m_unprune_confirmation_required == required) return;
    m_unprune_confirmation_required = required;
    Q_EMIT unpruneConfirmationRequiredChanged();
}

void SettingsModel::refresh()
{
    if (m_stopping) return;
    runCommand([](interfaces::Node&, ArgsManager&) { return QString{}; }, /*status_check=*/true);
}

void SettingsModel::refreshDisplaySettings()
{
    if (m_stopping) return;
    m_preference_refresh_requested = true;
    finishPreferenceRefresh();
}

void SettingsModel::finishPreferenceRefresh()
{
    if (m_stopping || m_pending_commands || m_submitting_commands || !m_preference_refresh_requested) return;
    m_preference_refresh_requested = false;
    runCommand([](interfaces::Node&, ArgsManager&) { return QString{}; }, /*status_check=*/true);
}

void SettingsModel::applySnapshot(Snapshot snapshot, bool update_status_error)
{
    const QPointer<SettingsModel> observer{this};
    const bool initial = !m_ready;
    const DirtySnapshot before = dirtySnapshot();
    m_last_committed_snapshot = std::make_shared<Snapshot>(snapshot);

    if (!m_running_initialized && snapshot.effective.ready) {
        m_running_initialized = true;
        m_running_listen = snapshot.running_listen;
        m_running_server = snapshot.running_server;
        m_running_prune_target_mib = snapshot.running_prune_mib;
        m_running_proxy_value = NormalizedProxyComparison(snapshot.running_proxy);
        m_running_tor_value = NormalizedOnionComparison(snapshot.running_tor);
        m_running_dbcache_size_mib = snapshot.running_dbcache;
        m_running_max_mempool_size_mb = snapshot.running_mempool;
        m_running_script_threads = snapshot.running_threads;
    }

    const bool listen_changed = m_listen != snapshot.listen;
    const bool natpmp_changed = m_natpmp != snapshot.natpmp;
    const bool server_changed = m_server != snapshot.server;
    const bool prev_prune = prune();
    const bool next_prune = snapshot.prune_target_mib > 0;
    const bool prune_changed = prev_prune != next_prune;
    const int next_prune_gb = next_prune ? QmlCoreSettings::PruneMiBToGB(snapshot.prune_target_mib)
        : (snapshot.remembered_prune_mib > 0 ? QmlCoreSettings::PruneMiBToGB(snapshot.remembered_prune_mib) : m_prune_size_gb);
    const bool prune_gb_changed = m_prune_size_gb != next_prune_gb;
    const QString next_prune_text = next_prune ? QString::number(snapshot.prune_target_mib)
        : (snapshot.remembered_prune_mib > 0 ? QString::number(snapshot.remembered_prune_mib) : m_prune_input_text);
    const bool prune_text_changed = m_prune_input_text != next_prune_text || !m_prune_input_error.isEmpty();

    const bool next_proxy_enabled = ProxyValueEnabled(snapshot.proxy_next_start);
    const QString next_proxy_address = next_proxy_enabled ? snapshot.proxy_next_start
        : (!snapshot.proxy_remembered.isEmpty() ? snapshot.proxy_remembered : m_proxy_address);
    const bool proxy_enabled_changed = m_proxy_enabled != next_proxy_enabled;
    const bool proxy_address_changed = m_proxy_address != next_proxy_address;

    const bool next_tor_enabled = ProxyValueEnabled(snapshot.tor_next_start);
    const QString next_tor_address = next_tor_enabled ? snapshot.tor_next_start
        : (!snapshot.tor_remembered.isEmpty() ? snapshot.tor_remembered : m_tor_address);
    const bool tor_enabled_changed = m_tor_enabled != next_tor_enabled;
    const bool tor_address_changed = m_tor_address != next_tor_address;

    const bool dbcache_changed = m_dbcache_size_mib != snapshot.dbcache;
    const bool mempool_changed = m_max_mempool_size_mb != snapshot.mempool;
    const bool threads_changed = m_script_threads != snapshot.threads;
    const bool limits_changed = m_min_script_threads != snapshot.min_threads;
    const bool data_dir_changed = m_data_dir != snapshot.data_dir;
    const bool default_data_dir_changed = m_default_data_dir != snapshot.default_data_dir;
    const bool language_changed = m_language != snapshot.language;
    const bool display_unit_changed = m_display_unit != snapshot.display_unit;
    const bool transaction_urls_changed = m_third_party_transaction_urls != snapshot.transaction_urls;
    const bool hide_amounts_changed = m_hide_amounts != snapshot.hide_amounts;
    const bool money_font_changed = m_money_font_choice != snapshot.money_font;
    const bool statuses_changed = initial || m_core_setting_statuses != snapshot.statuses;

    m_listen = snapshot.listen;
    m_natpmp = snapshot.natpmp;
    m_server = snapshot.server;
    m_prune_target_mib = snapshot.prune_target_mib;
    if (snapshot.prune_target_mib > 0) {
        m_remembered_prune_target_mib = snapshot.prune_target_mib;
    } else if (snapshot.remembered_prune_mib > 0) {
        m_remembered_prune_target_mib = snapshot.remembered_prune_mib;
    }
    m_prune_size_gb = next_prune_gb;
    if (m_prune_input_error.isEmpty() || next_prune) {
        m_prune_input_text = next_prune_text;
    }
    m_proxy_enabled = next_proxy_enabled;
    m_proxy_address = next_proxy_address;
    m_tor_enabled = next_tor_enabled;
    m_tor_address = next_tor_address;
    m_tor_next_start = NormalizedOnionComparison(snapshot.tor_next_start);
    m_dbcache_size_mib = snapshot.dbcache;
    m_max_mempool_size_mb = snapshot.mempool;
    m_script_threads = snapshot.threads;
    m_min_script_threads = snapshot.min_threads;
    m_data_dir = std::move(snapshot.data_dir);
    m_default_data_dir = std::move(snapshot.default_data_dir);
    m_core_setting_statuses = std::move(snapshot.statuses);
    m_language = std::move(snapshot.language);
    m_available_languages = std::move(snapshot.languages);
    m_display_unit = snapshot.display_unit;
    m_third_party_transaction_urls = std::move(snapshot.transaction_urls);
    m_money_font_choice = std::move(snapshot.money_font);
    m_hide_amounts = snapshot.hide_amounts;
    m_preference_watch.update(std::move(snapshot.watch));
    m_ready = true;

    if (update_status_error && !snapshot.core_error.isEmpty()) {
        setStatusError(snapshot.core_error);
        if (!observer || m_stopping) return;
    }

    if (initial) { Q_EMIT availableLanguagesChanged(); if (!observer || m_stopping) return; }
    if (listen_changed) { Q_EMIT listenChanged(m_listen); if (!observer || m_stopping) return; }
    if (natpmp_changed) { Q_EMIT natpmpChanged(m_natpmp); if (!observer || m_stopping) return; }
    if (server_changed) { Q_EMIT serverChanged(m_server); if (!observer || m_stopping) return; }
    if (prune_changed) { Q_EMIT pruneChanged(prune()); if (!observer || m_stopping) return; }
    if (prune_gb_changed) { Q_EMIT pruneSizeGBChanged(m_prune_size_gb); if (!observer || m_stopping) return; }
    if (prune_text_changed) { Q_EMIT pruneTargetInputChanged(); if (!observer || m_stopping) return; }
    if (proxy_enabled_changed) { Q_EMIT proxyEnabledChanged(m_proxy_enabled); if (!observer || m_stopping) return; }
    if (proxy_address_changed) { Q_EMIT proxyAddressChanged(m_proxy_address); if (!observer || m_stopping) return; }
    if (tor_enabled_changed) { Q_EMIT torEnabledChanged(m_tor_enabled); if (!observer || m_stopping) return; }
    if (tor_address_changed) { Q_EMIT torAddressChanged(m_tor_address); if (!observer || m_stopping) return; }
    if (dbcache_changed) { Q_EMIT dbcacheSizeMiBChanged(m_dbcache_size_mib); if (!observer || m_stopping) return; }
    if (mempool_changed) { Q_EMIT maxMempoolSizeMBChanged(m_max_mempool_size_mb); if (!observer || m_stopping) return; }
    if (limits_changed) { Q_EMIT threadLimitsChanged(); if (!observer || m_stopping) return; }
    if (threads_changed) { Q_EMIT scriptThreadsChanged(m_script_threads); if (!observer || m_stopping) return; }
    if (data_dir_changed) { Q_EMIT dataDirChanged(m_data_dir); if (!observer || m_stopping) return; }
    if (default_data_dir_changed) { Q_EMIT dataDirDefaultsChanged(); if (!observer || m_stopping) return; }
    if (language_changed) { Q_EMIT languageChanged(); if (!observer || m_stopping) return; }
    if (display_unit_changed) { Q_EMIT displayUnitChanged(m_display_unit); if (!observer || m_stopping) return; }
    if (transaction_urls_changed) { Q_EMIT thirdPartyTransactionUrlsChanged(); if (!observer || m_stopping) return; }
    if (hide_amounts_changed) { Q_EMIT hideAmountsChanged(); if (!observer || m_stopping) return; }
    if (money_font_changed) {
        Q_EMIT moneyFontChoiceChanged();
        if (!observer || m_stopping) return;
        Q_EMIT moneyFontChanged();
        if (!observer || m_stopping) return;
    }
    if (statuses_changed) { Q_EMIT coreSettingStatusesChanged(); if (!observer || m_stopping) return; }
    emitDirtySignals(before);
    if (!observer || m_stopping) return;
    if (initial) Q_EMIT settingsReadyChanged();
}

void SettingsModel::runCommand(std::function<QString(interfaces::Node&, ArgsManager&)> command, bool status_check)
{
    if (m_stopping) return;
    const QPointer<SettingsModel> observer{this};
    ++m_submitting_commands;
    const auto submitting = qScopeGuard([observer] { if (observer) --observer->m_submitting_commands; });
    auto write_status = std::make_shared<std::atomic<int>>(SettingsPending);
    if (!status_check) m_operation_state = write_status;
    const quint64 revision = status_check ? m_command_revision : ++m_command_revision;
    ++m_pending_commands;
    const bool clear_error = !status_check && (!m_error.isEmpty() || !m_status_error.isEmpty());
    const bool was_pending = m_pending;
    m_pending = true;
    if (clear_error) { m_error.clear(); m_status_error.clear(); }

    const bool started = submitWork(
        [node = &m_node, args = &m_args, command = std::move(command), write_status] {
            QString error;
            try { error = command(*node, *args); } catch (...) { write_status->store(SettingsUncertain); throw; }
            write_status->store(error.isEmpty() ? SettingsApplied : SettingsFailed);
            return std::make_pair(readSnapshot(*node, *args), error);
        },
        [observer, revision, status_check](auto result) {
            if (!observer || observer->m_stopping) return;
            if (revision == observer->m_command_revision) {
                if (status_check) observer->setStatusError({});
                if (!observer || observer->m_stopping) return;
                if (revision == observer->m_command_revision) observer->applySnapshot(std::move(result.first), /*update_status_error=*/true);
            } else if (result.second.isEmpty()) {
                const DirtySnapshot before = observer->dirtySnapshot();
                observer->m_last_committed_snapshot = std::make_shared<Snapshot>(std::move(result.first));
                observer->emitDirtySignals(before);
            }
            if (!observer || observer->m_stopping) return;
            if (revision == observer->m_command_revision && !result.second.isEmpty()) observer->setError(result.second);
            if (!observer || observer->m_stopping) return;
            if (--observer->m_pending_commands == 0) observer->setPending(false);
            if (observer && !observer->m_stopping && !status_check && revision == observer->m_command_revision) {
                Q_EMIT observer->settingsOperationChanged();
            }
            if (observer && !observer->m_stopping) observer->finishPreferenceRefresh();
        },
        [observer, write_status, revision, status_check](std::exception_ptr exception) {
            if (write_status->load() == SettingsPending) write_status->store(SettingsFailed);
            if (!observer || observer->m_stopping) return;
            QString error;
            try { std::rethrow_exception(exception); }
            catch (const std::exception& e) { error = QString::fromUtf8(e.what()); }
            catch (...) { error = tr("Unable to load or save settings."); }
            if (status_check) {
                if (revision == observer->m_command_revision) observer->setStatusError(error);
            } else if (revision == observer->m_command_revision) {
                observer->setError(error);
            }
            if (!observer || observer->m_stopping) return;
            if (--observer->m_pending_commands == 0) observer->setPending(false);
            if (observer && !observer->m_stopping && !status_check && revision == observer->m_command_revision) {
                Q_EMIT observer->settingsOperationChanged();
            }
        });

    if (!started) write_status->store(SettingsFailed);
    if (!observer || m_stopping) return;
    if (clear_error) { Q_EMIT settingsErrorChanged(); if (!observer || m_stopping) return; }
    if (!was_pending && m_pending) { Q_EMIT settingsPendingChanged(); if (!observer || m_stopping) return; }
    if (!status_check) Q_EMIT settingsOperationChanged();
}

void SettingsModel::commitCoreEdits(std::vector<effectivesettings::Edit> edits, CoreSection section,
                                    bool accept_redownload, bool is_proxy_save)
{
    if (m_stopping || edits.empty()) return;
    const QPointer<SettingsModel> observer{this};
    ++m_submitting_commands;
    const auto submitting = qScopeGuard([observer] { if (observer) --observer->m_submitting_commands; });
    auto write_status = std::make_shared<std::atomic<int>>(SettingsPending);
    m_operation_state = write_status;
    const quint64 revision = ++m_command_revision;
    const quint64 section_revision = ++m_section_revisions[static_cast<size_t>(section)];
    ++m_pending_commands;
    const bool was_pending = m_pending;
    m_pending = true;
    const bool clear_error = !m_error.isEmpty() || !m_status_error.isEmpty();
    m_error.clear();
    m_status_error.clear();
    setSectionError(section, {});
    if (!observer || m_stopping) return;
    if (is_proxy_save) {
        m_proxy_save_pending = true;
        Q_EMIT proxySaveChanged();
        if (!observer || m_stopping) return;
    }

    struct CommitOutput {
        effectivesettings::Result commit;
        Snapshot snapshot;
    };

    const auto rollback_section = [](const QPointer<SettingsModel>& target, CoreSection target_section,
                                     const Snapshot* committed_snapshot, bool apply_full_snapshot) {
        if (!target || target->m_stopping) return;
        const bool prev_listen = target->m_listen;
        const bool prev_natpmp = target->m_natpmp;
        const bool prev_server = target->m_server;
        const bool prev_prune = target->prune();
        const int prev_mempool = target->m_max_mempool_size_mb;
        const int prev_dbcache = target->m_dbcache_size_mib;
        const int prev_threads = target->m_script_threads;

        if (apply_full_snapshot && committed_snapshot) {
            target->applySnapshot(*committed_snapshot, /*update_status_error=*/false);
            if (!target || target->m_stopping) return;
        } else if (committed_snapshot) {
            switch (target_section) {
            case CoreSection::Connection:
                target->m_listen = committed_snapshot->listen;
                target->m_natpmp = committed_snapshot->natpmp;
                target->m_server = committed_snapshot->server;
                break;
            case CoreSection::Storage:
                target->m_prune_target_mib = committed_snapshot->prune_target_mib;
                break;
            case CoreSection::Mempool:
                target->m_max_mempool_size_mb = committed_snapshot->mempool;
                break;
            case CoreSection::Dbcache:
                target->m_dbcache_size_mib = committed_snapshot->dbcache;
                break;
            case CoreSection::Threads:
                target->m_script_threads = committed_snapshot->threads;
                break;
            case CoreSection::Proxy:
                break;
            }
        }

        // Snap back switches/fields when a Core save failed and applySnapshot
        // did not already emit a rollback notification.
        const bool emit_if_changed_already = !apply_full_snapshot;
        switch (target_section) {
        case CoreSection::Connection:
            if (emit_if_changed_already || target->m_listen == prev_listen) { Q_EMIT target->listenChanged(target->m_listen); if (!target || target->m_stopping) return; }
            if (emit_if_changed_already || target->m_natpmp == prev_natpmp) { Q_EMIT target->natpmpChanged(target->m_natpmp); if (!target || target->m_stopping) return; }
            if (emit_if_changed_already || target->m_server == prev_server) { Q_EMIT target->serverChanged(target->m_server); }
            break;
        case CoreSection::Storage:
            if (emit_if_changed_already || target->prune() == prev_prune) { Q_EMIT target->pruneChanged(target->prune()); if (!target || target->m_stopping) return; }
            Q_EMIT target->pruneTargetInputChanged();
            break;
        case CoreSection::Mempool:
            if (emit_if_changed_already || target->m_max_mempool_size_mb == prev_mempool) Q_EMIT target->maxMempoolSizeMBChanged(target->m_max_mempool_size_mb);
            break;
        case CoreSection::Dbcache:
            if (emit_if_changed_already || target->m_dbcache_size_mib == prev_dbcache) Q_EMIT target->dbcacheSizeMiBChanged(target->m_dbcache_size_mib);
            break;
        case CoreSection::Threads:
            if (emit_if_changed_already || target->m_script_threads == prev_threads) Q_EMIT target->scriptThreadsChanged(target->m_script_threads);
            break;
        case CoreSection::Proxy:
            break;
        }
    };

    const bool started = submitWork(
        [node = &m_node, args = &m_args, edits = std::move(edits), accept_redownload, write_status]() mutable {
            auto committed = effectivesettings::CommitEdits(*node, *args, std::move(edits), accept_redownload);
            if (committed.outcome == effectivesettings::Outcome::Applied) {
                write_status->store(SettingsApplied);
            } else if (committed.outcome == effectivesettings::Outcome::Uncertain) {
                write_status->store(SettingsUncertain);
            } else {
                write_status->store(SettingsFailed);
            }
            return CommitOutput{std::move(committed), readSnapshot(*node, *args)};
        },
        [observer, revision, section_revision, section, is_proxy_save, rollback_section](CommitOutput output) {
            if (!observer || observer->m_stopping) return;
            const bool is_latest = (revision == observer->m_command_revision);
            const bool is_latest_section = (section_revision == observer->m_section_revisions[static_cast<size_t>(section)]);
            const auto& committed = output.commit;
            const bool ok = committed.outcome == effectivesettings::Outcome::Applied;
            const bool needs_redownload = committed.validation.requires_redownload;

            if (is_latest_section) {
                if (ok) {
                    if (section == CoreSection::Storage) {
                        observer->m_prune_input_error.clear();
                        observer->setUnpruneConfirmationRequired(false);
                    }
                    observer->setSectionError(section, {});
                    if (is_latest) observer->setError({});
                } else if (needs_redownload) {
                    observer->setUnpruneConfirmationRequired(true);
                    observer->setSectionError(section, {});
                    if (is_latest) observer->setError({});
                } else {
                    const QString message = committed.error.isEmpty()
                        ? tr("Unable to save settings.") : committed.error;
                    observer->setSectionError(section, message);
                    if (!observer || observer->m_stopping) return;
                    if (is_latest) {
                        observer->setError(message);
                        if (!observer || observer->m_stopping) return;
                    }
                    if (section == CoreSection::Storage && committed.validation.errors.contains(effectivesettings::Key::Prune)) {
                        observer->m_prune_input_error = committed.validation.errors.at(effectivesettings::Key::Prune);
                        Q_EMIT observer->pruneTargetInputChanged();
                    }
                }
                if (!observer || observer->m_stopping) return;
            }

            if (ok) {
                if (is_latest) {
                    observer->applySnapshot(std::move(output.snapshot), /*update_status_error=*/false);
                    if (!observer || observer->m_stopping) return;
                } else {
                    const DirtySnapshot before = observer->dirtySnapshot();
                    observer->m_last_committed_snapshot = std::make_shared<Snapshot>(std::move(output.snapshot));
                    observer->emitDirtySignals(before);
                    if (!observer || observer->m_stopping) return;
                }
            } else if (is_latest_section) {
                rollback_section(observer, section, &output.snapshot, /*apply_full_snapshot=*/is_latest);
                if (!observer || observer->m_stopping) return;
            } else if (is_latest) {
                observer->applySnapshot(std::move(output.snapshot), /*update_status_error=*/false);
                if (!observer || observer->m_stopping) return;
            }

            if (is_proxy_save) {
                observer->m_proxy_save_pending = false;
                Q_EMIT observer->proxySaveChanged();
                if (!observer || observer->m_stopping) return;
                Q_EMIT observer->proxySaveFinished(ok, ok ? QString{} : (committed.error.isEmpty() ? tr("Unable to save proxy settings.") : committed.error));
                if (!observer || observer->m_stopping) return;
            }
            if (--observer->m_pending_commands == 0) observer->setPending(false);
            if (observer && !observer->m_stopping && is_latest) Q_EMIT observer->settingsOperationChanged();
            if (observer && !observer->m_stopping) observer->finishPreferenceRefresh();
        },
        [observer, write_status, revision, section_revision, section, is_proxy_save, rollback_section](std::exception_ptr exception) {
            if (write_status->load() == SettingsPending) write_status->store(SettingsFailed);
            if (!observer || observer->m_stopping) return;
            const bool is_latest = (revision == observer->m_command_revision);
            const bool is_latest_section = (section_revision == observer->m_section_revisions[static_cast<size_t>(section)]);
            QString error;
            try { std::rethrow_exception(exception); }
            catch (const std::exception& e) { error = QString::fromUtf8(e.what()); }
            catch (...) { error = tr("Unable to save settings."); }
            if (is_latest_section) {
                observer->setSectionError(section, error);
                if (!observer || observer->m_stopping) return;
            }
            if (is_latest) {
                observer->setError(error);
                if (!observer || observer->m_stopping) return;
            }
            if (is_latest_section) {
                const auto last_snapshot = observer->m_last_committed_snapshot;
                rollback_section(observer, section, last_snapshot.get(), /*apply_full_snapshot=*/is_latest);
                if (!observer || observer->m_stopping) return;
            }
            if (is_proxy_save) {
                observer->m_proxy_save_pending = false;
                Q_EMIT observer->proxySaveChanged();
                if (!observer || observer->m_stopping) return;
                Q_EMIT observer->proxySaveFinished(false, error);
                if (!observer || observer->m_stopping) return;
            }
            if (--observer->m_pending_commands == 0) observer->setPending(false);
            if (observer && !observer->m_stopping && is_latest) {
                Q_EMIT observer->settingsOperationChanged();
            }
        });

    if (!started) write_status->store(SettingsFailed);
    if (!observer || m_stopping) return;
    if (clear_error) { Q_EMIT settingsErrorChanged(); if (!observer || m_stopping) return; }
    if (!was_pending && m_pending) { Q_EMIT settingsPendingChanged(); if (!observer || m_stopping) return; }
    Q_EMIT settingsOperationChanged();
}

bool SettingsModel::connectionSettingsDirty() const
{
    if (!m_running_initialized || !m_last_committed_snapshot) return false;
    return m_last_committed_snapshot->listen != m_running_listen
        || m_last_committed_snapshot->server != m_running_server;
}

bool SettingsModel::storageSettingsDirty() const
{
    if (!m_running_initialized || !m_last_committed_snapshot) return false;
    return m_last_committed_snapshot->prune_target_mib != m_running_prune_target_mib;
}

bool SettingsModel::proxySettingsDirty() const
{
    if (!m_running_initialized || !m_last_committed_snapshot) return false;
    return NormalizedProxyComparison(m_last_committed_snapshot->proxy_next_start) != m_running_proxy_value
        || NormalizedOnionComparison(m_last_committed_snapshot->tor_next_start) != m_running_tor_value;
}

bool SettingsModel::mempoolSettingsDirty() const
{
    if (!m_running_initialized || !m_last_committed_snapshot) return false;
    return m_last_committed_snapshot->mempool != m_running_max_mempool_size_mb;
}

bool SettingsModel::developerSettingsDirty() const
{
    if (!m_running_initialized || !m_last_committed_snapshot) return false;
    return m_last_committed_snapshot->dbcache != m_running_dbcache_size_mib
        || m_last_committed_snapshot->threads != m_running_script_threads;
}

bool SettingsModel::restartRequired() const
{
    return connectionSettingsDirty() || storageSettingsDirty() || proxySettingsDirty()
        || mempoolSettingsDirty() || developerSettingsDirty();
}

SettingsModel::DirtySnapshot SettingsModel::dirtySnapshot() const
{
    return {
        connectionSettingsDirty(),
        storageSettingsDirty(),
        proxySettingsDirty(),
        mempoolSettingsDirty(),
        developerSettingsDirty(),
        restartRequired(),
    };
}

void SettingsModel::emitDirtySignals(const DirtySnapshot& before)
{
    const QPointer<SettingsModel> observer{this};
    if (connectionSettingsDirty() != before.connection) { Q_EMIT connectionSettingsDirtyChanged(); if (!observer || m_stopping) return; }
    if (storageSettingsDirty() != before.storage) { Q_EMIT storageSettingsDirtyChanged(); if (!observer || m_stopping) return; }
    if (proxySettingsDirty() != before.proxy) { Q_EMIT proxySettingsDirtyChanged(); if (!observer || m_stopping) return; }
    if (mempoolSettingsDirty() != before.mempool) { Q_EMIT mempoolSettingsDirtyChanged(); if (!observer || m_stopping) return; }
    if (developerSettingsDirty() != before.developer) { Q_EMIT developerSettingsDirtyChanged(); if (!observer || m_stopping) return; }
    if (restartRequired() != before.restart) Q_EMIT restartRequiredChanged();
}

QVariantMap SettingsModel::coreSettingStatuses() const
{
    QVariantMap statuses = m_core_setting_statuses;
    if (!m_ready || m_stopping) {
        for (const auto& name : QmlCoreSettings::CoreSettingNames()) {
            auto status = statuses.value(name).toMap();
            status.insert(QStringLiteral("canEdit"), false);
            statuses.insert(name, status);
        }
    }
    return statuses;
}

QVariantMap SettingsModel::coreSettingStatus(const QString& name) const
{
    return coreSettingStatuses().value(name).toMap();
}

bool SettingsModel::canEditCoreSetting(const QString& name) const
{
    if (!m_ready || m_stopping) return false;
    return coreSettingStatus(name).value(QStringLiteral("canEdit"), false).toBool();
}

void SettingsModel::setListen(bool value)
{
    if (!canEditCoreSetting(QStringLiteral("listen"))) return;
    const QPointer<SettingsModel> observer{this};
    if (m_listen != value) {
        m_listen = value;
        Q_EMIT listenChanged(m_listen);
        if (!observer || m_stopping) return;
    }
    commitCoreEdits({{effectivesettings::Key::Listen, value}}, CoreSection::Connection);
}

void SettingsModel::setNatpmp(bool value)
{
    if (!canEditCoreSetting(QStringLiteral("natpmp"))) return;
    const QPointer<SettingsModel> observer{this};
    if (m_natpmp != value) {
        m_natpmp = value;
        Q_EMIT natpmpChanged(m_natpmp);
        if (!observer || m_stopping) return;
    }
    commitCoreEdits({{effectivesettings::Key::Natpmp, value}}, CoreSection::Connection);
}

void SettingsModel::setServer(bool value)
{
    if (!canEditCoreSetting(QStringLiteral("server"))) return;
    const QPointer<SettingsModel> observer{this};
    if (m_server != value) {
        m_server = value;
        Q_EMIT serverChanged(m_server);
        if (!observer || m_stopping) return;
    }
    commitCoreEdits({{effectivesettings::Key::Server, value}}, CoreSection::Connection);
}

void SettingsModel::setPrune(bool enabled)
{
    if (!canEditCoreSetting(QStringLiteral("prune"))) return;
    if (enabled) {
        setUnpruneConfirmationRequired(false);
        const int64_t target = m_remembered_prune_target_mib > 0
            ? m_remembered_prune_target_mib
            : QmlCoreSettings::PruneGBToMiB(std::max(1, m_prune_size_gb));
        commitCoreEdits({{effectivesettings::Key::Prune, target}}, CoreSection::Storage);
    } else {
        const std::optional<effectivesettings::Value> remembered = m_prune_target_mib > 0
            ? std::make_optional<effectivesettings::Value>(m_prune_target_mib)
            : (m_remembered_prune_target_mib > 0
                ? std::make_optional<effectivesettings::Value>(m_remembered_prune_target_mib)
                : std::nullopt);
        commitCoreEdits({{effectivesettings::Key::Prune, int64_t{0}, remembered}}, CoreSection::Storage, /*accept_redownload=*/false);
    }
}

void SettingsModel::setPruneSizeGB(int size_gb)
{
    if (!canEditCoreSetting(QStringLiteral("prune"))) return;
    const int clamped = std::max(1, size_gb);
    const int64_t target = QmlCoreSettings::PruneGBToMiB(clamped);
    if (!prune()) {
        m_prune_size_gb = clamped;
        m_remembered_prune_target_mib = target;
        m_prune_input_text = QString::number(target);
        m_prune_input_error.clear();
        Q_EMIT pruneSizeGBChanged(m_prune_size_gb);
        Q_EMIT pruneTargetInputChanged();
        return;
    }
    commitCoreEdits({{effectivesettings::Key::Prune, target}}, CoreSection::Storage);
}

void SettingsModel::editPruneTarget(const QString& text)
{
    if (!canEditCoreSetting(QStringLiteral("prune"))) return;
    m_prune_input_text = text.left(65);
    const auto parsed = settingsparse::Integer(m_prune_input_text);
    if (!parsed) {
        m_prune_input_error = tr("Enter a whole number.");
        Q_EMIT pruneTargetInputChanged();
        return;
    }
    if (*parsed == 0) {
        m_prune_input_error.clear();
        Q_EMIT pruneTargetInputChanged();
        setPrune(false);
        return;
    }
    if (*parsed < 0 || (*parsed > 1 && *parsed < 550)) {
        m_prune_input_error = tr("Use disabled, manual pruning (1), or a target of at least 550 MiB.");
        Q_EMIT pruneTargetInputChanged();
        return;
    }
    m_prune_input_error.clear();
    Q_EMIT pruneTargetInputChanged();
    commitCoreEdits({{effectivesettings::Key::Prune, *parsed}}, CoreSection::Storage);
}

void SettingsModel::discardPruneInput()
{
    const QString restored = m_prune_target_mib > 0 ? QString::number(m_prune_target_mib)
        : (m_remembered_prune_target_mib > 0 ? QString::number(m_remembered_prune_target_mib) : QString{});
    if (m_prune_input_text == restored && m_prune_input_error.isEmpty()) return;
    m_prune_input_text = restored;
    m_prune_input_error.clear();
    setSectionError(CoreSection::Storage, {});
    Q_EMIT pruneTargetInputChanged();
}

void SettingsModel::confirmUnprune()
{
    if (!canEditCoreSetting(QStringLiteral("prune"))) return;
    setUnpruneConfirmationRequired(false);
    const std::optional<effectivesettings::Value> remembered = m_prune_target_mib > 0
        ? std::make_optional<effectivesettings::Value>(m_prune_target_mib)
        : (m_remembered_prune_target_mib > 0
            ? std::make_optional<effectivesettings::Value>(m_remembered_prune_target_mib)
            : std::nullopt);
    commitCoreEdits({{effectivesettings::Key::Prune, int64_t{0}, remembered}}, CoreSection::Storage, /*accept_redownload=*/true);
}

void SettingsModel::cancelUnprune()
{
    setUnpruneConfirmationRequired(false);
    Q_EMIT pruneChanged(prune());
}

void SettingsModel::setProxyEnabled(bool enabled)
{
    if (!canEditCoreSetting(QStringLiteral("proxy"))) return;
    const QString addr = m_proxy_address.isEmpty() ? defaultProxyAddress() : m_proxy_address;
    saveProxySettings(enabled, addr, m_tor_enabled, m_tor_address);
}

void SettingsModel::setProxyAddress(const QString& address)
{
    if (!canEditCoreSetting(QStringLiteral("proxy"))) return;
    saveProxySettings(m_proxy_enabled, address, m_tor_enabled, m_tor_address);
}

void SettingsModel::setTorEnabled(bool enabled)
{
    if (!canEditCoreSetting(QStringLiteral("onion"))) return;
    const QString addr = m_tor_address.isEmpty() ? defaultProxyAddress() : m_tor_address;
    saveProxySettings(m_proxy_enabled, m_proxy_address, enabled, addr);
}

void SettingsModel::setTorAddress(const QString& address)
{
    if (!canEditCoreSetting(QStringLiteral("onion"))) return;
    saveProxySettings(m_proxy_enabled, m_proxy_address, m_tor_enabled, address);
}

bool SettingsModel::saveProxySettings(bool proxy_enabled, const QString& proxy_address, bool tor_enabled, const QString& tor_address)
{
    if (!m_ready || m_stopping || m_proxy_save_pending) return false;
    const QString trimmed_proxy = proxy_address.trimmed();
    const QString trimmed_tor = tor_address.trimmed();
    const bool proxy_editable = canEditCoreSetting(QStringLiteral("proxy"));
    const bool onion_editable = canEditCoreSetting(QStringLiteral("onion"));

    if (proxy_editable && proxy_enabled) {
        const QString err = validateProxyLocation(trimmed_proxy);
        if (!err.isEmpty()) {
            setSectionError(CoreSection::Proxy, err);
            Q_EMIT proxySaveFinished(false, err);
            return false;
        }
    }
    if (onion_editable && tor_enabled) {
        const QString err = validateProxyLocation(trimmed_tor);
        if (!err.isEmpty()) {
            setSectionError(CoreSection::Proxy, err);
            Q_EMIT proxySaveFinished(false, err);
            return false;
        }
    }

    std::vector<effectivesettings::Edit> edits;
    const QString saved_proxy = m_proxy_address.isEmpty() ? defaultProxyAddress() : m_proxy_address.trimmed();
    const QString saved_tor = m_tor_address.isEmpty() ? defaultProxyAddress() : m_tor_address.trimmed();
    const bool onion_has_rw = coreSettingStatus(QStringLiteral("onion")).value(QStringLiteral("hasRwSetting")).toBool();
    const bool proxy_changed = proxy_enabled != m_proxy_enabled
        || (proxy_enabled && trimmed_proxy != m_proxy_address.trimmed())
        || (!proxy_enabled && !trimmed_proxy.isEmpty() && trimmed_proxy != saved_proxy);
    const bool tor_changed = tor_enabled != m_tor_enabled
        || (tor_enabled && trimmed_tor != m_tor_address.trimmed())
        || (!tor_enabled && !trimmed_tor.isEmpty() && trimmed_tor != saved_tor)
        || (!tor_enabled && onion_has_rw && m_tor_next_start == QStringLiteral("0"));
    if (proxy_editable && proxy_changed) {
        const QString value = proxy_enabled ? trimmed_proxy : QStringLiteral("0");
        const std::optional<effectivesettings::Value> remembered = !trimmed_proxy.isEmpty()
            ? std::make_optional<effectivesettings::Value>(trimmed_proxy) : std::nullopt;
        edits.push_back({effectivesettings::Key::Proxy, value, remembered});
    }
    if (onion_editable && tor_changed) {
        // Write empty string (not "0"/false) when disabling separate Tor proxy
        // so Core continues routing .onion over the default proxy when set.
        const QString value = tor_enabled ? trimmed_tor : QString{};
        const std::optional<effectivesettings::Value> remembered = !trimmed_tor.isEmpty()
            ? std::make_optional<effectivesettings::Value>(trimmed_tor) : std::nullopt;
        edits.push_back({effectivesettings::Key::Onion, value, remembered});
    }
    if (edits.empty()) {
        Q_EMIT proxySaveFinished(true, {});
        return true;
    }

    commitCoreEdits(std::move(edits), CoreSection::Proxy, /*accept_redownload=*/false, /*is_proxy_save=*/true);
    return true;
}

void SettingsModel::setDbcacheSizeMiB(int value)
{
    if (!canEditCoreSetting(QStringLiteral("dbcache"))) return;
    if (value < m_min_dbcache_size_mib || value > m_max_dbcache_size_mib) {
        setSectionError(CoreSection::Dbcache,
            tr("Enter a cache size between %1 and %2 MiB.").arg(m_min_dbcache_size_mib).arg(m_max_dbcache_size_mib));
        Q_EMIT dbcacheSizeMiBChanged(m_dbcache_size_mib);
        return;
    }
    const QPointer<SettingsModel> observer{this};
    if (m_dbcache_size_mib != value) {
        m_dbcache_size_mib = value;
        Q_EMIT dbcacheSizeMiBChanged(m_dbcache_size_mib);
        if (!observer || m_stopping) return;
    }
    commitCoreEdits({{effectivesettings::Key::Dbcache, int64_t{value}}}, CoreSection::Dbcache);
}

void SettingsModel::setDbcacheSizeText(const QString& text)
{
    if (!canEditCoreSetting(QStringLiteral("dbcache"))) return;
    const auto parsed = settingsparse::Integer(text);
    if (!parsed) {
        setSectionError(CoreSection::Dbcache, tr("Enter a whole number."));
        return;
    }
    if (*parsed < m_min_dbcache_size_mib || *parsed > m_max_dbcache_size_mib) {
        setSectionError(CoreSection::Dbcache,
            tr("Enter a cache size between %1 and %2 MiB.").arg(m_min_dbcache_size_mib).arg(m_max_dbcache_size_mib));
        Q_EMIT dbcacheSizeMiBChanged(m_dbcache_size_mib);
        return;
    }
    commitCoreEdits({{effectivesettings::Key::Dbcache, *parsed}}, CoreSection::Dbcache);
}

void SettingsModel::setScriptThreads(int value)
{
    if (!canEditCoreSetting(QStringLiteral("par"))) return;
    if (value < m_min_script_threads || value > m_max_script_threads) {
        setSectionError(CoreSection::Threads,
            tr("Enter a thread count from %1 to %2 (0 for automatic).").arg(m_min_script_threads).arg(m_max_script_threads));
        Q_EMIT scriptThreadsChanged(m_script_threads);
        return;
    }
    const QPointer<SettingsModel> observer{this};
    if (m_script_threads != value) {
        m_script_threads = value;
        Q_EMIT scriptThreadsChanged(m_script_threads);
        if (!observer || m_stopping) return;
    }
    commitCoreEdits({{effectivesettings::Key::Threads, int64_t{value}}}, CoreSection::Threads);
}

void SettingsModel::setScriptThreadsText(const QString& text)
{
    if (!canEditCoreSetting(QStringLiteral("par"))) return;
    const auto parsed = settingsparse::Integer(text);
    if (!parsed) {
        setSectionError(CoreSection::Threads, tr("Enter a whole number."));
        return;
    }
    if (*parsed < m_min_script_threads || *parsed > m_max_script_threads) {
        setSectionError(CoreSection::Threads,
            tr("Enter a thread count from %1 to %2 (0 for automatic).").arg(m_min_script_threads).arg(m_max_script_threads));
        Q_EMIT scriptThreadsChanged(m_script_threads);
        return;
    }
    commitCoreEdits({{effectivesettings::Key::Threads, *parsed}}, CoreSection::Threads);
}

void SettingsModel::setMaxMempoolSizeMB(int value)
{
    if (!canEditCoreSetting(QStringLiteral("maxmempool"))) return;
    if (value < 0) {
        setSectionError(CoreSection::Mempool, tr("Enter a mempool size of 0 MB or more."));
        Q_EMIT maxMempoolSizeMBChanged(m_max_mempool_size_mb);
        return;
    }
    if (m_max_mempool_size_mb == value && coreSettingStatus(QStringLiteral("maxmempool")).value(QStringLiteral("hasRwSetting")).toBool()) return;
    const QPointer<SettingsModel> observer{this};
    if (m_max_mempool_size_mb != value) {
        m_max_mempool_size_mb = value;
        Q_EMIT maxMempoolSizeMBChanged(m_max_mempool_size_mb);
        if (!observer || m_stopping) return;
    }
    commitCoreEdits({{effectivesettings::Key::Mempool, int64_t{value}}}, CoreSection::Mempool);
}

void SettingsModel::setMaxMempoolSizeText(const QString& text)
{
    if (!canEditCoreSetting(QStringLiteral("maxmempool"))) return;
    const auto parsed = settingsparse::Integer(text);
    if (!parsed) {
        setSectionError(CoreSection::Mempool, tr("Enter a whole number."));
        return;
    }
    if (*parsed < 0) {
        setSectionError(CoreSection::Mempool, tr("Enter a mempool size of 0 MB or more."));
        Q_EMIT maxMempoolSizeMBChanged(m_max_mempool_size_mb);
        return;
    }
    if (*parsed > std::numeric_limits<int>::max()) {
        setSectionError(CoreSection::Mempool, tr("The mempool size is too large."));
        Q_EMIT maxMempoolSizeMBChanged(m_max_mempool_size_mb);
        return;
    }
    commitCoreEdits({{effectivesettings::Key::Mempool, *parsed}}, CoreSection::Mempool);
}

QStringList SettingsModel::buildAvailableLanguages()
{
    QStringList languages;
    languages << QString{};

    // Core's bitcoin_<tag>.qm only covers the Widgets GUI, so list the
    // languages that have an app translation.
    const QString prefix{QStringLiteral("bitcoin_qml_")};
    const QStringList files = QDir(QStringLiteral(":/translations")).entryList({prefix + "*.qm"}, QDir::Files);
    QStringList tags;
    for (const QString& file : files) {
        tags << file.mid(prefix.size()).chopped(3);
    }
    tags.sort(Qt::CaseInsensitive);
    languages << tags;
    return languages;
}

QString SettingsModel::languageCoverageNote(const QString& locale_tag) const
{
    // Leaves room for text kept in English on purpose, like RPC console output.
    constexpr int FULL_TRANSLATION_PERCENT{90};
    if (locale_tag.isEmpty()) return {};
    static const QHash<QString, int> coverage = [] {
        QHash<QString, int> result;
        QFile coverage_file(QStringLiteral(":/translations/translation_coverage.json"));
        if (coverage_file.open(QIODevice::ReadOnly)) {
            const QJsonObject object = QJsonDocument::fromJson(coverage_file.readAll()).object();
            for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
                result.insert(it.key(), it.value().toInt());
            }
        }
        return result;
    }();
    const int percent = coverage.value(locale_tag, 0);
    if (percent >= FULL_TRANSLATION_PERCENT) return {};
    //: Shown under a language in the language picker. %1 is the share of translated text.
    return tr("Partially translated (%1%)").arg(percent);
}

void SettingsModel::persistGuiSetting(const QString& key, const QVariant& value)
{
    if (!m_ready || m_stopping) return;
    runCommand([key, value](interfaces::Node&, ArgsManager&) { return SaveGuiSetting(key, value); });
}

void SettingsModel::setLanguage(const QString& new_language)
{
    if (!canEditCoreSetting(QStringLiteral("lang")) || new_language == m_language) return;
    if (new_language.size() > 64) { setError(tr("The selected language is not available.")); return; }
    runCommand([new_language](interfaces::Node&, ArgsManager& args) {
        if (!buildAvailableLanguages().contains(new_language)) return tr("The selected language is not available.");
        QString error;
        if (QmlCoreSettings::WriteRwSettings(args, {QStringLiteral("lang")}, [&] {
                return QmlCoreSettings::WriteCoreSettingOverride(args, QStringLiteral("lang"), common::SettingsValue{new_language.toStdString()});
            }, &error)) {
            error = SaveGuiSetting(SettingsKeys::LANGUAGE, new_language);
        }
        return error;
    });
}

QString SettingsModel::languageLabel(const QString& locale_tag) const
{
    if (locale_tag.isEmpty()) {
        return QObject::tr("System default");
    }
    if (!m_available_languages.contains(locale_tag)) return tr("Unavailable translation (%1)").arg(locale_tag.left(64));
    QLocale locale(locale_tag);
    QString native = locale.nativeLanguageName();
    if (native.isEmpty()) {
        return locale_tag;
    }
    native[0] = native[0].toUpper();
    QString english = QLocale::languageToString(locale.language());
    if (locale_tag.contains('_')) {
        QString native_territory = locale.nativeTerritoryName();
        if (!native_territory.isEmpty()) {
            native += QStringLiteral(" (%1)").arg(native_territory);
        }
        english += QStringLiteral(" (%1)").arg(QLocale::territoryToString(locale.territory()));
    }
    return QStringLiteral("%1 \u2014 %2").arg(native, english);
}

void SettingsModel::setDisplayUnit(int new_display_unit)
{
    new_display_unit = NormalizeDisplayUnit(new_display_unit);
    if (!m_ready || m_stopping || new_display_unit == m_display_unit) return;
    m_display_unit = new_display_unit;
    const QPointer<SettingsModel> observer{this};
    persistGuiSetting(SettingsKeys::DISPLAY_UNIT, new_display_unit);
    if (observer && !m_stopping) Q_EMIT displayUnitChanged(m_display_unit);
}

void SettingsModel::setThirdPartyTransactionUrls(const QString& urls)
{
    if (!m_ready || m_stopping || urls == m_third_party_transaction_urls) return;
    m_third_party_transaction_urls = urls;
    const QPointer<SettingsModel> observer{this};
    persistGuiSetting(SettingsKeys::THIRD_PARTY_TRANSACTION_URLS, urls);
    if (observer && !m_stopping) Q_EMIT thirdPartyTransactionUrlsChanged();
}

QVariantList SettingsModel::thirdPartyTransactionLinks(const QString& txid) const
{
    if (txid.isEmpty() || m_third_party_transaction_urls.isEmpty()) return {};
    QVariantList links;
    const QStringList urls = m_third_party_transaction_urls.split(QLatin1Char('|'), Qt::SkipEmptyParts);
    for (QString url : urls) {
        url = url.trimmed();
        if (!url.contains(QStringLiteral("%s"))) continue;
        const QUrl parsed{url, QUrl::StrictMode};
        if (!IsThirdPartyTransactionUrlSchemeAllowed(parsed)) continue;
        const QString host = parsed.host();
        if (host.isEmpty()) continue;
        QVariantMap link;
        link.insert(QStringLiteral("host"), host);
        link.insert(QStringLiteral("url"), url.replace(QStringLiteral("%s"), txid));
        links.push_back(link);
    }
    return links;
}

void SettingsModel::setMoneyFontChoice(const QString& choice)
{
    const QString normalized = choice == MONEY_FONT_BEST_SYSTEM ? QString{MONEY_FONT_BEST_SYSTEM} : QString{MONEY_FONT_EMBEDDED};
    if (!m_ready || m_stopping || normalized == m_money_font_choice) return;
    m_money_font_choice = normalized;
    const QPointer<SettingsModel> observer{this};
    persistGuiSetting(SettingsKeys::MONEY_FONT_CHOICE, normalized);
    if (!observer || m_stopping) return;
    Q_EMIT moneyFontChoiceChanged();
    if (observer && !m_stopping) Q_EMIT moneyFontChanged();
}

void SettingsModel::setHideAmounts(bool hide)
{
    if (!m_ready || m_stopping || hide == m_hide_amounts) return;
    m_hide_amounts = hide;
    const QPointer<SettingsModel> observer{this};
    Q_EMIT hideAmountsChanged();
    if (observer && !m_stopping) persistGuiSetting(SettingsKeys::HIDE_AMOUNTS, hide);
}

QFont SettingsModel::moneyFont() const
{
    if (m_money_font_choice == MONEY_FONT_BEST_SYSTEM) {
        return QFontDatabase::systemFont(QFontDatabase::FixedFont);
    }
    QFont font{QStringLiteral("Roboto Mono")};
    font.setStyleName(QStringLiteral("Regular"));
    return font;
}

QString SettingsModel::displayUnitLabel() const
{
    return QmlBitcoinUnits::label(QmlBitcoinUnits::fromDisplayUnit(m_display_unit));
}

QString SettingsModel::displayUnitLabelForAmount(qint64 satoshi) const
{
    return QmlBitcoinUnits::displayLabel(QmlBitcoinUnits::fromDisplayUnit(m_display_unit), satoshi);
}
