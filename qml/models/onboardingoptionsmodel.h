// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_ONBOARDINGOPTIONSMODEL_H
#define BITCOIN_QML_MODELS_ONBOARDINGOPTIONSMODEL_H

#include <qml/asynctask.h>
#include <qml/core_settings.h>
#include <qml/executor.h>
#include <qml/guithread.h>
#include <qml/models/core_settings_model.h>
#include <qml/onboarding_settings.h>
#include <qml/onboarding_storage.h>

#include <QObject>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariantMap>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

class ArgsManager;

namespace QmlDataDir {
struct StorageSpaceResult;
} // namespace QmlDataDir

class OnboardingOptionsModel : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString dataDir READ dataDir NOTIFY dataDirChanged)
    Q_PROPERTY(QString getDefaultDataDirString READ getDefaultDataDirString NOTIFY dataDirDefaultsChanged)
    Q_PROPERTY(QString pruneTargetText READ pruneTargetText NOTIFY pruneTargetInputChanged)
    Q_PROPERTY(QString pruneTargetError READ pruneTargetError NOTIFY pruneTargetInputChanged)
    Q_PROPERTY(bool prune READ prune WRITE setPrune NOTIFY pruneChanged)
    Q_PROPERTY(int pruneSizeGB READ pruneSizeGB WRITE setPruneSizeGB NOTIFY pruneSizeGBChanged)
    Q_PROPERTY(bool listen READ listen WRITE setListen NOTIFY listenChanged)
    Q_PROPERTY(bool natpmp READ natpmp WRITE setNatpmp NOTIFY natpmpChanged)
    Q_PROPERTY(bool server READ server WRITE setServer NOTIFY serverChanged)
    Q_PROPERTY(bool proxyEnabled READ proxyEnabled WRITE setProxyEnabled NOTIFY proxyEnabledChanged)
    Q_PROPERTY(QString proxyAddress READ proxyAddress WRITE setProxyAddress NOTIFY proxyAddressChanged)
    Q_PROPERTY(bool torEnabled READ torEnabled WRITE setTorEnabled NOTIFY torEnabledChanged)
    Q_PROPERTY(QString torAddress READ torAddress WRITE setTorAddress NOTIFY torAddressChanged)
    Q_PROPERTY(QObject* coreSettings READ coreSettings CONSTANT)
    Q_PROPERTY(QVariantMap coreSettingStatuses READ coreSettingStatuses NOTIFY coreSettingStatusesChanged)
    Q_PROPERTY(bool validationPending READ validationPending NOTIFY validationPendingChanged)
    Q_PROPERTY(QString previewError READ previewError NOTIFY previewErrorChanged)
    Q_PROPERTY(bool canFinish READ canFinish NOTIFY canFinishChanged)
    Q_PROPERTY(bool setupCommitPending READ setupCommitPending NOTIFY setupCommitChanged)
    Q_PROPERTY(bool setupCommitted READ setupCommitted NOTIFY setupCommitChanged)
    Q_PROPERTY(QString setupCommitError READ setupCommitError NOTIFY setupCommitChanged)
    Q_PROPERTY(bool connectionSettingsDirty READ dirtyState CONSTANT)
    Q_PROPERTY(bool storageSettingsDirty READ dirtyState CONSTANT)
    Q_PROPERTY(bool proxySettingsDirty READ dirtyState CONSTANT)
    Q_PROPERTY(bool unpruneConfirmationRequired READ dirtyState CONSTANT)
    Q_PROPERTY(bool unpruningConfirmed READ unpruningConfirmed NOTIFY unpruningConfirmedChanged)
    Q_PROPERTY(QString connectionError READ emptyError CONSTANT)
    Q_PROPERTY(QString storageError READ emptyError CONSTANT)
    Q_PROPERTY(bool proxySavePending READ proxySavePending NOTIFY proxySaveChanged)
    Q_PROPERTY(QString proxySaveError READ proxySaveError NOTIFY proxySaveChanged)
    Q_PROPERTY(int assumedBlockchainSize READ assumedBlockchainSize NOTIFY assumedSizesChanged)
    Q_PROPERTY(int assumedChainstateSize READ assumedChainstateSize NOTIFY assumedSizesChanged)
    // The last custom directory chosen, kept after switching to the default one
    // so the location card can offer it again.
    Q_PROPERTY(QString customDataDir READ customDataDir NOTIFY customDataDirStringChanged)
    Q_PROPERTY(bool existingProfile READ existingProfile NOTIFY storageStatusChanged)
    // The storage card that matches an existing profile's current setting, as a
    // CoreSettingsModel::StorageChoice, or -1 for a new profile.
    Q_PROPERTY(int currentStorageChoice READ currentStorageChoice NOTIFY storageStatusChanged)
    // Advisory text for the full-storage card of an existing profile.
    Q_PROPERTY(QString fullStorageAdvisory READ fullStorageAdvisory NOTIFY storageStatusChanged)
    Q_PROPERTY(bool storageCheckPending READ storageCheckPending NOTIFY storageStatusChanged)
    Q_PROPERTY(int storageAvailableGB READ storageAvailableGB NOTIFY storageStatusChanged)
    Q_PROPERTY(QString storageAvailableText READ storageAvailableText NOTIFY storageStatusChanged)
    Q_PROPERTY(QString storageWarningText READ storageWarningText NOTIFY storageStatusChanged)
    Q_PROPERTY(QString storageErrorText READ storageErrorText NOTIFY storageStatusChanged)
    Q_PROPERTY(int storageMinimumRequiredGB READ storageMinimumRequiredGB NOTIFY storageStatusChanged)
    Q_PROPERTY(int fullStorageRequiredGB READ fullStorageRequiredGB NOTIFY storageStatusChanged)
    Q_PROPERTY(int reducedStorageRequiredGB READ reducedStorageRequiredGB NOTIFY storageStatusChanged)
    Q_PROPERTY(bool storageEnoughForSelected READ storageEnoughForSelected NOTIFY storageStatusChanged)
    Q_PROPERTY(bool storageEnoughForFull READ storageEnoughForFull NOTIFY storageStatusChanged)
    Q_PROPERTY(bool storageEnoughForReduced READ storageEnoughForReduced NOTIFY storageStatusChanged)
    Q_PROPERTY(bool storageEnoughForCustom READ storageEnoughForCustom NOTIFY storageStatusChanged)
    Q_PROPERTY(bool storageRecommendPrune READ storageRecommendPrune NOTIFY storageStatusChanged)

public:
    explicit OnboardingOptionsModel(std::vector<std::string> argv, bool can_listen_ipc,
                                    execution::Executor& executor, QObject* parent = nullptr,
                                    guithread::Post post = {});
    ~OnboardingOptionsModel() override;

    enum PreparationState { PreparationIdle, PreparationPending, PreparationSucceeded, PreparationFailed, PreparationUncertain };
    Q_ENUM(PreparationState)
    Q_PROPERTY(PreparationState preparationState READ preparationState NOTIFY preparationStateChanged)
    PreparationState preparationState() const { return PreparationState(m_preparation_state->load()); }

    enum SetupCommit { SetupIdle, SetupPending, SetupCommitted, SetupFailed, SetupUncertain };
    Q_ENUM(SetupCommit)

    struct ProfileCallbacks {
        std::function<QmlOnboardingSettings::ProfileResult(const QmlOnboardingSettings::ApplyRequest&)> write;
        std::function<QmlOnboardingSettings::ProfileResult(const QmlOnboardingSettings::ProfileResult&)> query;
        std::function<QmlOnboardingSettings::ProfileResult(const QmlOnboardingSettings::ProfileResult&)> complete;
    };

    using CommitCallback = std::function<std::pair<bool, QString>(const QmlOnboardingSettings::ApplyRequest&)>;
    void configureSettingsCommit(ArgsManager& args);
    void setSettingsCommitCallback(CommitCallback port);
    void setProfileCallbacks(ProfileCallbacks callbacks) { m_profile_callbacks = std::move(callbacks); }
    Q_INVOKABLE void querySetupOutcome();
    Q_INVOKABLE void retrySetupChecks();
    Q_INVOKABLE void completeSavedSetup();
    Q_PROPERTY(bool setupPartial READ setupPartial NOTIFY setupCommitChanged)
    Q_PROPERTY(bool setupUncertain READ setupUncertain NOTIFY setupCommitChanged)
    bool setupPartial() const { return m_profile_result.replacement_written && !m_profile_result.completed; }
    bool setupUncertain() const { return m_profile_result.uncertain; }
    Q_INVOKABLE void commitSettings();
    QString unpruneConsentKey() const;
    bool unpruningConfirmed() const { return !m_unprune_consent.isEmpty() && m_unprune_consent == unpruneConsentKey(); }
    //! Accepts unpruning for the current settings and data directory.
    Q_INVOKABLE void confirmUnpruning();
    bool setupCommitPending() const { return m_commit_pending || m_setup_commit->load() == SetupPending; }
    bool setupCommitted() const { return m_profile_result.completed; }
    QString setupCommitError() const { return m_setup_error; }
    std::shared_ptr<const std::atomic<int>> setupCommitStatus() const { return m_setup_commit; }
    // Keep args and the preparation callback's dependencies alive until nodePrepared.
    void prepareNode(ArgsManager& args, std::function<bool()> prepare_node);

    void beginShutdown();
    void close();
    bool shutdownComplete() const { return m_shutdown_published; }
    bool uiOpen() const { return !m_stopping; }
    bool validationPending() const { return m_preview_pending; }
    QString dataDir() const { return m_data_dir; }
    QString getDefaultDataDirString() const;
    QUrl getDefaultDataDirectory() const;
    QString getCustomDataDirString() const;
    QString customDataDir() const { return m_custom_datadir_string; }
    Q_INVOKABLE QString validateCustomDataDir(const QString& path) const;
    Q_INVOKABLE bool selectCustomDataDir(const QString& path);
    Q_INVOKABLE void useDefaultDataDir();

    QString pruneTargetText() const { return m_core_settings.pruneTargetText(); }
    QString pruneTargetError() const { return m_core_settings.pruneTargetError(); }
    Q_INVOKABLE void editPruneTarget(const QString& text) { m_core_settings.changePruneTargetText(text); }
    Q_INVOKABLE void discardPruneInput() { m_core_settings.discardPruneInput(); }
    Q_INVOKABLE void confirmUnprune() {}
    Q_INVOKABLE void cancelUnprune() {}
    bool prune() const { return m_core_settings.values().prune; }
    void setPrune(bool prune);
    int pruneSizeGB() const { return m_core_settings.values().prune_size_gb; }
    void setPruneSizeGB(int prune_size_gb);
    bool listen() const { return m_core_settings.values().listen; }
    void setListen(bool listen);
    bool natpmp() const { return m_core_settings.values().natpmp; }
    void setNatpmp(bool natpmp);
    bool server() const { return m_core_settings.values().server; }
    void setServer(bool server);

    bool proxyEnabled() const { return m_core_settings.values().proxy_enabled; }
    void setProxyEnabled(bool enabled);
    QString proxyAddress() const { return m_core_settings.values().proxy_address; }
    void setProxyAddress(const QString& address);
    bool torEnabled() const { return m_core_settings.values().tor_enabled; }
    void setTorEnabled(bool enabled);
    QString torAddress() const { return m_core_settings.values().tor_address; }
    void setTorAddress(const QString& address);

    QObject* coreSettings() { return &m_core_settings; }
    QVariantMap coreSettingStatuses() const { return m_core_settings.statuses(); }
    QString previewError() const { return m_preview_error; }
    bool canFinish() const { return m_check_passed && checksAvailable(); }
    bool dirtyState() const { return false; }
    int assumedBlockchainSize() const { return m_assumed_blockchain_size; }
    int assumedChainstateSize() const { return m_assumed_chainstate_size; }
    bool existingProfile() const { return m_profile.existing_profile; }
    int currentStorageChoice() const;
    QString fullStorageAdvisory() const;
    bool storageCheckPending() const { return m_storage_check_pending; }
    int storageAvailableGB() const;
    QString storageAvailableText() const;
    QString storagePathMessage() const { return m_storage_path_message; }
    QString storageWarningText() const;
    QString storageErrorText() const { return m_storage_error_text; }
    int storageMinimumRequiredGB() const;
    int fullStorageRequiredGB() const;
    int prunedStorageRequiredGB() const;
    int reducedStorageRequiredGB() const { return m_storage_info.reduced_required_gb; }
    int selectedStorageRequiredGB() const;
    bool storageEnoughForSelected() const;
    bool storageEnoughForFull() const;
    bool storageEnoughForReduced() const { return m_storage_info.enough_for_reduced; }
    bool storageEnoughForCustom() const { return m_storage_info.enough_for_custom; }
    bool storageRecommendPrune() const { return m_storage_info.recommend_prune; }

    Q_INVOKABLE QString defaultProxyAddress() const;
    Q_INVOKABLE QString validateProxyLocation(const QString& location) const { return QmlCoreSettings::ProxyValidationError(location); }
    Q_INVOKABLE bool saveProxySettings(bool proxy_enabled, const QString& proxy_address, bool tor_enabled, const QString& tor_address);
    bool proxySavePending() const { return false; }
    QString proxySaveError() const { return m_proxy_save_error; }
    QString emptyError() const { return {}; }

    QmlOnboardingSettings::ApplyRequest applyRequest() const;

Q_SIGNALS:
    void nodePrepared(bool success, const QString& error);
    void nodePreparationFinished(PreparationState outcome, const QString& error);
    void setupCommitChanged();
    void settingsCommitted();
    void preparationStateChanged();
    void dataDirDefaultsChanged();
    void customDataDirStringChanged(QString path);
    void dataDirChanged(QString path);
    void pruneTargetInputChanged();
    void pruneChanged(bool prune);
    void pruneSizeGBChanged(int prune_size_gb);
    void listenChanged(bool listen);
    void natpmpChanged(bool natpmp);
    void serverChanged(bool server);
    void proxyEnabledChanged(bool enabled);
    void proxyAddressChanged(QString address);
    void torEnabledChanged(bool enabled);
    void torAddressChanged(QString address);
    void proxySaveChanged();
    void proxySaveFinished(bool success, const QString& error);
    void coreSettingStatusesChanged();
    void previewErrorChanged();
    void validationPendingChanged();
    void dataDirSelectionFinished(bool success, const QString& error);
    void shutdownFinished();
    void canFinishChanged();
    void assumedSizesChanged();
    void storageStatusChanged();
    void unpruningConfirmedChanged();

private:
    bool checksAvailable() const;
    void syncUnpruningConfirmed();
    void notifyCanFinish();
    void closeReaders();
    void drainAll();
    void finishDrain();
    void finishCommit(QmlOnboardingSettings::ProfileResult result);
    void finishNodePreparation(bool success, const QString& error);
    void setDataDir(const QString& path);
    void refreshPreview();
    void startPreview();
    void applyPreview(const QmlOnboardingSettings::PreviewResult& preview, quint64 context);
    void setPreviewPending(bool pending);
    void requestStorageCheck();
    void applyStorageCheckResult(const QmlDataDir::StorageSpaceResult& result);
    void emitStorageStatusChanged();
    QmlCoreSettings::Values coreValues() const;
    QmlOnboardingStorage::State storageState() const;
    QmlOnboardingStorage::Info storageInfo() const { return m_storage_info; }
    void publishShutdown();
    void setPreviewError(const QString& error);

    ProfileCallbacks m_profile_callbacks;
    QmlOnboardingSettings::ProfileResult m_profile_result;
    bool m_check_passed{false};
    bool m_commit_pending{false};
    bool m_readers_closing{false};
    bool m_readers_drained{false};
    bool m_commit_drained{false};
    bool m_draining{false};
    bool m_preparation_success{false};
    bool m_terminal_scheduled{false};
    QString m_preparation_error;
    UiPreferencesNamespace m_settings_namespace;
    std::shared_ptr<std::atomic<int>> m_setup_commit{std::make_shared<std::atomic<int>>(SetupIdle)};
    QString m_setup_error;
    QString m_unprune_consent;
    bool m_last_unpruning_confirmed{false};

    guithread::Post m_post;
    std::shared_ptr<execution::WorkerQueue> m_core;
    std::shared_ptr<execution::WorkerQueue> m_commit_queue;
    std::unique_ptr<execution::AsyncTask> m_preview_task;
    std::unique_ptr<execution::AsyncTask> m_storage_task;
    std::unique_ptr<execution::AsyncTask> m_check_task;
    QString m_default_data_dir;
    QUrl m_default_data_directory;
    bool m_preparation_started{false};
    bool m_preparation_terminal_pending{false};
    bool m_preparation_published{false};
    bool m_shutdown_published{false};
    quint64 m_path_revision{0};
    QString m_path_source;
    QmlOnboardingStorage::Info m_storage_info;
    std::shared_ptr<std::atomic<int>> m_preparation_state{std::make_shared<std::atomic<int>>(PreparationIdle)};
    bool m_preparing{false};
    bool m_stopping{false};
    bool m_shutdown_requested{false};
    bool m_preview_pending{true};
    bool m_path_pending{false};
    std::shared_ptr<const std::vector<std::string>> m_argv;
    bool m_can_listen_ipc;
    QString m_data_dir;
    QString m_resolved_data_dir;
    int64_t m_current_prune_target_mib{0};
    QString m_choices_data_dir;
    QmlOnboardingSettings::DataDirSource m_data_dir_source{QmlOnboardingSettings::DataDirSource::Default};
    QString m_custom_datadir_string;
    QString m_custom_datadir_display;
    CoreSettingsModel m_core_settings;
    QString m_preview_error;
    QmlOnboardingSettings::ProfileSummary m_profile;
    int m_assumed_blockchain_size{0};
    int m_assumed_chainstate_size{0};
    uint64_t m_storage_available_bytes{0};
    bool m_storage_check_pending{false};
    bool m_storage_result_valid{false};
    bool m_prune_auto_recommended{false};
    QString m_storage_path_message;
    QString m_storage_error_text;
    QString m_proxy_save_error;
};

#endif // BITCOIN_QML_MODELS_ONBOARDINGOPTIONSMODEL_H
