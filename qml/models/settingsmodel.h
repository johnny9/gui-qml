// Copyright (c) 2022-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_SETTINGSMODEL_H
#define BITCOIN_QML_MODELS_SETTINGSMODEL_H

#include <common/args.h>
#include <common/settings.h>
#include <common/system.h>
#include <kernel/caches.h>
#include <kernel/mempool_options.h>
#include <node/caches.h>
#include <node/chainstatemanager_args.h>
#include <policy/policy.h>
#include <txdb.h>
#include <validation.h>

#include <qml/core_settings.h>
#include <qml/effectivesettings.h>
#include <qml/executor.h>
#include <qml/guithread.h>
#include <qml/models/settings_keys.h>
#include <qml/outcomequeue.h>
#include <qml/preferenceswatch.h>

#include <QFont>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <vector>

namespace interfaces {
class Node;
}

/** Post-startup application and Bitcoin Core settings model.
 * Core setting writes validate and commit atomically through effectivesettings
 * on the configured settings queue (Queue::Priority in production); display
 * and language preferences persist off the GUI thread.
 */
class SettingsModel : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool settingsReady READ settingsReady NOTIFY settingsReadyChanged)
    Q_PROPERTY(bool settingsPending READ settingsPending NOTIFY settingsPendingChanged)
    Q_PROPERTY(QString settingsError READ settingsError NOTIFY settingsErrorChanged)

    // Core settings
    Q_PROPERTY(bool listen READ listen WRITE setListen NOTIFY listenChanged)
    Q_PROPERTY(bool natpmp READ natpmp WRITE setNatpmp NOTIFY natpmpChanged)
    Q_PROPERTY(bool server READ server WRITE setServer NOTIFY serverChanged)
    Q_PROPERTY(bool prune READ prune WRITE setPrune NOTIFY pruneChanged)
    Q_PROPERTY(int pruneSizeGB READ pruneSizeGB WRITE setPruneSizeGB NOTIFY pruneSizeGBChanged)
    Q_PROPERTY(QString pruneTargetText READ pruneTargetText NOTIFY pruneTargetInputChanged)
    Q_PROPERTY(QString pruneTargetError READ pruneTargetError NOTIFY pruneTargetInputChanged)
    Q_PROPERTY(bool unpruneConfirmationRequired READ unpruneConfirmationRequired NOTIFY unpruneConfirmationRequiredChanged)
    Q_PROPERTY(bool proxyEnabled READ proxyEnabled WRITE setProxyEnabled NOTIFY proxyEnabledChanged)
    Q_PROPERTY(QString proxyAddress READ proxyAddress WRITE setProxyAddress NOTIFY proxyAddressChanged)
    Q_PROPERTY(bool torEnabled READ torEnabled WRITE setTorEnabled NOTIFY torEnabledChanged)
    Q_PROPERTY(QString torAddress READ torAddress WRITE setTorAddress NOTIFY torAddressChanged)
    Q_PROPERTY(bool proxySavePending READ proxySavePending NOTIFY proxySaveChanged)
    Q_PROPERTY(QString proxySaveError READ proxySaveError NOTIFY proxySaveChanged)
    Q_PROPERTY(int dbcacheSizeMiB READ dbcacheSizeMiB WRITE setDbcacheSizeMiB NOTIFY dbcacheSizeMiBChanged)
    Q_PROPERTY(int minDbcacheSizeMiB READ minDbcacheSizeMiB CONSTANT)
    Q_PROPERTY(int maxDbcacheSizeMiB READ maxDbcacheSizeMiB CONSTANT)
    Q_PROPERTY(int scriptThreads READ scriptThreads WRITE setScriptThreads NOTIFY scriptThreadsChanged)
    Q_PROPERTY(int minScriptThreads READ minScriptThreads NOTIFY threadLimitsChanged)
    Q_PROPERTY(int maxScriptThreads READ maxScriptThreads CONSTANT)
    Q_PROPERTY(int maxMempoolSizeMB READ maxMempoolSizeMB WRITE setMaxMempoolSizeMB NOTIFY maxMempoolSizeMBChanged)
    Q_PROPERTY(QString dataDir READ dataDir NOTIFY dataDirChanged)
    Q_PROPERTY(QString getDefaultDataDirString READ getDefaultDataDirString NOTIFY dataDirDefaultsChanged)

    // Per-section validation / write errors for rejected Core saves
    Q_PROPERTY(QString connectionError READ connectionError NOTIFY connectionErrorChanged)
    Q_PROPERTY(QString storageError READ storageError NOTIFY storageErrorChanged)
    Q_PROPERTY(QString mempoolError READ mempoolError NOTIFY mempoolErrorChanged)
    Q_PROPERTY(QString dbcacheError READ dbcacheError NOTIFY developerErrorChanged)
    Q_PROPERTY(QString scriptThreadsError READ scriptThreadsError NOTIFY developerErrorChanged)

    // Restart-required flags (saved next-start differs from running process)
    Q_PROPERTY(bool connectionSettingsDirty READ connectionSettingsDirty NOTIFY connectionSettingsDirtyChanged)
    Q_PROPERTY(bool storageSettingsDirty READ storageSettingsDirty NOTIFY storageSettingsDirtyChanged)
    Q_PROPERTY(bool proxySettingsDirty READ proxySettingsDirty NOTIFY proxySettingsDirtyChanged)
    Q_PROPERTY(bool mempoolSettingsDirty READ mempoolSettingsDirty NOTIFY mempoolSettingsDirtyChanged)
    Q_PROPERTY(bool developerSettingsDirty READ developerSettingsDirty NOTIFY developerSettingsDirtyChanged)
    Q_PROPERTY(bool restartRequired READ restartRequired NOTIFY restartRequiredChanged)

    // Per-setting metadata (canEdit, source, infoText, etc.)
    Q_PROPERTY(QVariantMap coreSettingStatuses READ coreSettingStatuses NOTIFY coreSettingStatusesChanged)

    // Display & language preferences
    Q_PROPERTY(QString language READ language WRITE setLanguage NOTIFY languageChanged)
    Q_PROPERTY(QString languageSummary READ languageSummary NOTIFY languageChanged)
    Q_PROPERTY(QStringList availableLanguages READ availableLanguages NOTIFY availableLanguagesChanged)
    Q_PROPERTY(int displayUnit READ displayUnit WRITE setDisplayUnit NOTIFY displayUnitChanged)
    Q_PROPERTY(QString displayUnitLabel READ displayUnitLabel NOTIFY displayUnitChanged)
    Q_PROPERTY(QString thirdPartyTransactionUrls READ thirdPartyTransactionUrls WRITE setThirdPartyTransactionUrls NOTIFY thirdPartyTransactionUrlsChanged)
    Q_PROPERTY(QString moneyFontChoice READ moneyFontChoice WRITE setMoneyFontChoice NOTIFY moneyFontChoiceChanged)
    Q_PROPERTY(QFont moneyFont READ moneyFont NOTIFY moneyFontChanged)
    Q_PROPERTY(bool hideAmounts READ hideAmounts WRITE setHideAmounts NOTIFY hideAmountsChanged)

public:
    enum SettingsOperationState { SettingsIdle, SettingsPending, SettingsApplied, SettingsFailed, SettingsUncertain };
    Q_ENUM(SettingsOperationState)

    explicit SettingsModel(interfaces::Node& node, execution::Executor& executor, ArgsManager& args = gArgs,
                           guithread::Post post = {}, execution::Queue queue_kind = execution::Queue::Node,
                           std::shared_ptr<execution::WorkerQueue> settings_queue = {});
    ~SettingsModel() override;

    bool uiOpen() const { return !m_stopping; }
    SettingsOperationState settingsOperationState() const { return SettingsOperationState(m_operation_state->load()); }
    quint64 settingsOperationId() const { return m_command_revision; }
    bool settingsReady() const { return m_ready; }
    bool settingsPending() const { return m_pending; }
    QString settingsError() const;

    void close();
    void beginShutdown();
    Q_INVOKABLE void refresh();
    Q_INVOKABLE void refreshDisplaySettings();

    // Core settings getters & setters
    bool listen() const { return m_listen; }
    void setListen(bool value);
    bool natpmp() const { return m_natpmp; }
    void setNatpmp(bool value);
    bool server() const { return m_server; }
    void setServer(bool value);

    bool prune() const { return m_prune_target_mib > 0; }
    void setPrune(bool enabled);
    int pruneSizeGB() const { return m_prune_size_gb; }
    void setPruneSizeGB(int size_gb);
    QString pruneTargetText() const { return m_prune_input_text; }
    QString pruneTargetError() const { return m_prune_input_error; }
    Q_INVOKABLE void editPruneTarget(const QString& text);
    Q_INVOKABLE void discardPruneInput();
    bool unpruneConfirmationRequired() const { return m_unprune_confirmation_required; }
    Q_INVOKABLE void confirmUnprune();
    Q_INVOKABLE void cancelUnprune();

    bool proxyEnabled() const { return m_proxy_enabled; }
    void setProxyEnabled(bool enabled);
    QString proxyAddress() const { return m_proxy_address; }
    void setProxyAddress(const QString& address);
    bool torEnabled() const { return m_tor_enabled; }
    void setTorEnabled(bool enabled);
    QString torAddress() const { return m_tor_address; }
    void setTorAddress(const QString& address);
    Q_INVOKABLE QString defaultProxyAddress() const { return QmlCoreSettings::DefaultProxyAddress(); }
    Q_INVOKABLE QString validateProxyLocation(const QString& location) const { return QmlCoreSettings::ProxyValidationError(location); }
    Q_INVOKABLE bool saveProxySettings(bool proxy_enabled, const QString& proxy_address, bool tor_enabled, const QString& tor_address);
    bool proxySavePending() const { return m_proxy_save_pending; }
    QString proxySaveError() const { return m_proxy_save_error; }

    int dbcacheSizeMiB() const { return m_dbcache_size_mib; }
    void setDbcacheSizeMiB(int value);
    Q_INVOKABLE void setDbcacheSizeText(const QString& text);
    int minDbcacheSizeMiB() const { return m_min_dbcache_size_mib; }
    int maxDbcacheSizeMiB() const { return m_max_dbcache_size_mib; }

    int scriptThreads() const { return m_script_threads; }
    void setScriptThreads(int value);
    Q_INVOKABLE void setScriptThreadsText(const QString& text);
    int minScriptThreads() const { return m_min_script_threads; }
    int maxScriptThreads() const { return m_max_script_threads; }

    int maxMempoolSizeMB() const { return m_max_mempool_size_mb; }
    void setMaxMempoolSizeMB(int value);
    Q_INVOKABLE void setMaxMempoolSizeText(const QString& text);

    QString dataDir() const { return m_data_dir; }
    QString getDefaultDataDirString() const { return m_default_data_dir; }

    QString connectionError() const { return m_connection_error; }
    QString storageError() const { return m_storage_error; }
    QString mempoolError() const { return m_mempool_error; }
    QString dbcacheError() const { return m_dbcache_error; }
    QString scriptThreadsError() const { return m_script_threads_error; }

    bool connectionSettingsDirty() const;
    bool storageSettingsDirty() const;
    bool proxySettingsDirty() const;
    bool mempoolSettingsDirty() const;
    bool developerSettingsDirty() const;
    bool restartRequired() const;

    QVariantMap coreSettingStatuses() const;
    Q_INVOKABLE QVariantMap coreSettingStatus(const QString& name) const;

    // Display & language settings
    QString language() const { return m_language; }
    void setLanguage(const QString& new_language);
    QString languageSummary() const { return languageLabel(m_language); }
    QStringList availableLanguages() const { return m_available_languages; }
    Q_INVOKABLE QString languageLabel(const QString& locale_tag) const;
    //! Empty for a fully translated language, otherwise how partial it is.
    Q_INVOKABLE QString languageCoverageNote(const QString& locale_tag) const;
    int displayUnit() const { return m_display_unit; }
    void setDisplayUnit(int new_display_unit);
    QString displayUnitLabel() const;
    Q_INVOKABLE QString displayUnitLabelForAmount(qint64 satoshi) const;
    QString thirdPartyTransactionUrls() const { return m_third_party_transaction_urls; }
    void setThirdPartyTransactionUrls(const QString& urls);
    Q_INVOKABLE QVariantList thirdPartyTransactionLinks(const QString& txid) const;
    QString moneyFontChoice() const { return m_money_font_choice; }
    void setMoneyFontChoice(const QString& choice);
    QFont moneyFont() const;
    bool hideAmounts() const { return m_hide_amounts; }
    void setHideAmounts(bool hide);

Q_SIGNALS:
    void settingsReadyChanged();
    void settingsPendingChanged();
    void settingsOperationChanged();
    void settingsErrorChanged();
    void shutdownFinished();
    void dataDirChanged(QString data_dir);
    void dataDirDefaultsChanged();
    void listenChanged(bool value);
    void natpmpChanged(bool value);
    void serverChanged(bool value);
    void pruneChanged(bool enabled);
    void pruneSizeGBChanged(int size_gb);
    void pruneTargetInputChanged();
    void unpruneConfirmationRequiredChanged();
    void proxyEnabledChanged(bool enabled);
    void proxyAddressChanged(QString address);
    void torEnabledChanged(bool enabled);
    void torAddressChanged(QString address);
    void proxySaveChanged();
    void proxySaveFinished(bool success, const QString& error);
    void dbcacheSizeMiBChanged(int value);
    void scriptThreadsChanged(int value);
    void threadLimitsChanged();
    void maxMempoolSizeMBChanged(int value);
    void connectionErrorChanged();
    void storageErrorChanged();
    void mempoolErrorChanged();
    void developerErrorChanged();
    void connectionSettingsDirtyChanged();
    void storageSettingsDirtyChanged();
    void proxySettingsDirtyChanged();
    void mempoolSettingsDirtyChanged();
    void developerSettingsDirtyChanged();
    void restartRequiredChanged();
    void coreSettingStatusesChanged();
    void languageChanged();
    void availableLanguagesChanged();
    void displayUnitChanged(int unit);
    void thirdPartyTransactionUrlsChanged();
    void moneyFontChoiceChanged();
    void moneyFontChanged();
    void hideAmountsChanged();

private:
    enum class CoreSection { Connection, Storage, Proxy, Mempool, Dbcache, Threads };

    struct DirtySnapshot {
        bool connection{false};
        bool storage{false};
        bool proxy{false};
        bool mempool{false};
        bool developer{false};
        bool restart{false};
    };

    struct Snapshot;
    static Snapshot readSnapshot(interfaces::Node& node, ArgsManager& args);
    static QStringList buildAvailableLanguages();

    void applySnapshot(Snapshot snapshot, bool update_status_error = false);
    void runCommand(std::function<QString(interfaces::Node&, ArgsManager&)> command, bool status_check = false);
    void commitCoreEdits(std::vector<effectivesettings::Edit> edits, CoreSection section,
                         bool accept_redownload = false, bool is_proxy_save = false);
    void persistGuiSetting(const QString& key, const QVariant& value);
    void finishPreferenceRefresh();

    bool canEditCoreSetting(const QString& name) const;
    void setPending(bool pending);
    void setError(const QString& error);
    void setStatusError(const QString& error);
    void setSectionError(CoreSection section, const QString& error);
    void setUnpruneConfirmationRequired(bool required);
    DirtySnapshot dirtySnapshot() const;
    void emitDirtySignals(const DirtySnapshot& before);

    void closeQueues(std::function<void()> drained = {});
    template <typename Work, typename Done, typename Failed>
    bool submitWork(Work work, Done done, Failed failed);

    interfaces::Node& m_node;
    ArgsManager& m_args;
    guithread::Post m_post;
    const execution::Queue m_queue;
    const bool m_owns_core_queue{true};
    std::shared_ptr<execution::WorkerQueue> m_core;
    std::shared_ptr<execution::OutcomeQueue> m_outcomes;
    bool m_queues_closing{false};
    preferences::Watch m_preference_watch{[this] { refreshDisplaySettings(); }};

    std::shared_ptr<std::atomic<int>> m_operation_state{std::make_shared<std::atomic<int>>(SettingsIdle)};
    bool m_ready{false};
    bool m_pending{false};
    int m_pending_commands{0};
    quint64 m_command_revision{0};
    std::array<quint64, 6> m_section_revisions{};
    std::shared_ptr<Snapshot> m_last_committed_snapshot;
    size_t m_submitting_commands{0};
    bool m_stopping{false};
    bool m_shutdown_started{false};
    bool m_preference_refresh_requested{false};
    QString m_error;
    QString m_status_error;

    // Core settings state (next-start values)
    bool m_listen{true};
    bool m_natpmp{false};
    bool m_server{false};
    int64_t m_prune_target_mib{0};
    int64_t m_remembered_prune_target_mib{0};
    int m_prune_size_gb{2};
    QString m_prune_input_text;
    QString m_prune_input_error;
    bool m_unprune_confirmation_required{false};
    bool m_proxy_enabled{false};
    QString m_proxy_address;
    bool m_tor_enabled{false};
    QString m_tor_address;
    QString m_tor_next_start;
    bool m_proxy_save_pending{false};
    QString m_proxy_save_error;
    int m_dbcache_size_mib{DEFAULT_KERNEL_CACHE / 1_MiB};
    const int m_min_dbcache_size_mib{MIN_DBCACHE_BYTES / 1_MiB};
    const int m_max_dbcache_size_mib{int(std::min<uint64_t>(MAX_DBCACHE_BYTES / 1_MiB, std::numeric_limits<int>::max()))};
    int m_script_threads{DEFAULT_SCRIPTCHECK_THREADS};
    int m_min_script_threads{-1};
    const int m_max_script_threads{MAX_SCRIPTCHECK_THREADS};
    int m_max_mempool_size_mb{DEFAULT_MAX_MEMPOOL_SIZE_MB};
    QString m_data_dir;
    QString m_default_data_dir;

    // Running-process baseline captured on initial ready snapshot (updated for live-only settings)
    bool m_running_initialized{false};
    bool m_running_listen{true};
    bool m_running_server{false};
    int64_t m_running_prune_target_mib{0};
    QString m_running_proxy_value;
    QString m_running_tor_value;
    int m_running_dbcache_size_mib{DEFAULT_KERNEL_CACHE / 1_MiB};
    int m_running_script_threads{DEFAULT_SCRIPTCHECK_THREADS};
    int m_running_max_mempool_size_mb{DEFAULT_MAX_MEMPOOL_SIZE_MB};

    // Per-section error messages
    QString m_connection_error;
    QString m_storage_error;
    QString m_mempool_error;
    QString m_dbcache_error;
    QString m_script_threads_error;

    QVariantMap m_core_setting_statuses;

    // Display & language state
    QString m_language;
    QStringList m_available_languages;
    int m_display_unit{0};
    QString m_third_party_transaction_urls;
    QString m_money_font_choice;
    bool m_hide_amounts{false};
};

#endif // BITCOIN_QML_MODELS_SETTINGSMODEL_H
