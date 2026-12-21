// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/onboardingoptionsmodel.h>

#include <qml/core_settings.h>
#include <qml/datadir.h>
#include <qml/guiconstants.h>
#include <qml/guithread.h>
#include <qml/onboarding_settings.h>
#include <qml/onboarding_storage.h>
#include <univalue.h>

#include <QPointer>
#include <QUrl>
#include <QVariantMap>

#include <exception>
#include <stdexcept>
#include <utility>

namespace {
struct InitialOnboarding {
    QmlOnboardingSettings::OnboardingStartupStatus status;
    QString default_path;
    QString active_display;
    QUrl default_url;
    bool is_default{false};
};
} // namespace

OnboardingOptionsModel::OnboardingOptionsModel(std::vector<std::string> argv, bool ipc,
                                               execution::Executor& executor, QObject* parent,
                                               guithread::Post post)
    : QObject(parent),
      m_post(guithread::ReliablePost(std::move(post))),
      m_core(std::make_shared<execution::WorkerQueue>(executor.makeQueue(execution::WorkerKind::Node))),
      m_commit_queue(std::make_shared<execution::WorkerQueue>(executor.makeQueue(execution::WorkerKind::Node))),
      m_preview_task(std::make_unique<execution::AsyncTask>(m_core, nullptr, m_post)),
      m_storage_task(std::make_unique<execution::AsyncTask>(m_core, nullptr, m_post)),
      m_check_task(std::make_unique<execution::AsyncTask>(m_core, nullptr, m_post)),
      m_can_listen_ipc(ipc)
{
    m_settings_namespace = UiPreferencesNamespace::Capture();
    m_core_settings.setReadyToStart(false);
    connect(&m_core_settings, &CoreSettingsModel::operationChanged, this, [this] {
        if (m_stopping) return;
        const QPointer<OnboardingOptionsModel> guard{this};
        notifyCanFinish();
        if (guard && !m_stopping) Q_EMIT pruneTargetInputChanged();
    });
    m_argv = std::make_shared<std::vector<std::string>>(std::move(argv));
    m_core_settings.setAfterChangeHandler([this](const QmlCoreSettings::Change& change, CoreSettingsModel::ChangeOrigin origin) {
        const QPointer<OnboardingOptionsModel> observer{this};
        QmlCoreSettings::EmitCoreSettingSignals(*this, change);
        if (!observer || m_stopping) return;
        if (origin == CoreSettingsModel::ChangeOrigin::User && (QmlCoreSettings::PruneChanged(change) || QmlCoreSettings::PruneSizeGBChanged(change))) {
            m_prune_auto_recommended = false;
            if (const auto target = QmlCoreSettings::PruneSetting(change.after);
                existingProfile() && change.accepted && target.isNum() && target.getInt<int64_t>() == m_current_prune_target_mib) {
                m_core_settings.clearTouched(QStringLiteral("prune"));
            }
            if (!observer || m_stopping) return;
            emitStorageStatusChanged();
        }
    });
    if (!m_argv) {
        m_preview_error = tr("Startup settings are unavailable.");
        m_preview_pending = false;
        return;
    }
    const QPointer<OnboardingOptionsModel> observer{this};
    if (!m_preview_task->replace(
            [argv = m_argv, ipc, identity = m_settings_namespace] {
                InitialOnboarding result;
                result.default_path = QmlDataDir::DefaultDataDirString();
                result.default_url = QUrl::fromLocalFile(result.default_path);
                result.status = QmlOnboardingSettings::ResolveOnboardingStartupStatus(*argv, ipc, &identity);
                result.active_display = QmlDataDir::DisplayPath(result.status.active_data_dir);
                result.is_default = QmlDataDir::IsDefaultDataDir(result.status.active_data_dir);
                return result;
            },
            [this](const InitialOnboarding& result) {
                if (m_stopping) return;
                const QPointer<OnboardingOptionsModel> guard{this};
                m_default_data_dir = result.default_path;
                m_default_data_directory = result.default_url;
                Q_EMIT dataDirDefaultsChanged();
                if (!guard || m_stopping) return;
                if (!result.status.ok) {
                    setPreviewError(result.status.error);
                    if (guard && !m_stopping) setPreviewPending(false);
                    return;
                }
                m_data_dir = result.status.active_data_dir;
                m_data_dir_source = result.status.data_dir_source;
                m_custom_datadir_string = result.is_default ? QString{} : m_data_dir;
                m_custom_datadir_display = result.is_default ? QString{} : result.active_display;
                Q_EMIT dataDirChanged(m_data_dir);
                if (!guard || m_stopping) return;
                Q_EMIT customDataDirStringChanged(m_custom_datadir_string);
                if (guard && !m_stopping) startPreview();
            },
            [this](std::exception_ptr) {
                if (m_stopping) return;
                const QPointer<OnboardingOptionsModel> guard{this};
                setPreviewError(tr("The startup settings could not be read."));
                if (guard && !m_stopping) setPreviewPending(false);
            })) {
        if (observer && !m_stopping) {
            setPreviewError(tr("The startup settings could not be read."));
            if (observer && !m_stopping) setPreviewPending(false);
        }
    }
}

OnboardingOptionsModel::~OnboardingOptionsModel()
{
    close();
    if (m_commit_queue) m_commit_queue->close();
}

void OnboardingOptionsModel::closeReaders()
{
    if (!std::exchange(m_readers_closing, true)) {
        if (m_preview_task) m_preview_task->close();
        if (m_storage_task) m_storage_task->close();
        if (m_check_task) m_check_task->close();
        if (m_core) m_core->close();
    }
}

void OnboardingOptionsModel::close()
{
    if (std::exchange(m_stopping, true)) return;
    ++m_path_revision;
    closeReaders();
    m_argv.reset();
    if (m_commit_queue && !m_preparing) m_commit_queue->close();
    m_core_settings.close();
}

void OnboardingOptionsModel::publishShutdown()
{
    if (m_shutdown_published) return;
    m_shutdown_published = true;
    Q_EMIT shutdownFinished();
}

void OnboardingOptionsModel::drainAll()
{
    if (std::exchange(m_draining, true)) return;
    closeReaders();
    if (m_commit_queue) m_commit_queue->close();
    const QPointer<OnboardingOptionsModel> observer{this};
    const auto post = m_post;
    m_core->whenDrained([observer, post] {
        post([observer] {
            if (!observer) return;
            observer->m_readers_drained = true;
            observer->finishDrain();
        });
    });
    m_commit_queue->whenDrained([observer, post] {
        post([observer] {
            if (!observer) return;
            observer->m_commit_drained = true;
            observer->finishDrain();
        });
    });
}

void OnboardingOptionsModel::finishDrain()
{
    if (!m_readers_drained || !m_commit_drained || m_terminal_scheduled) return;
    const bool emit_prep = m_preparation_terminal_pending && !m_preparation_published;
    const bool emit_shutdown = m_shutdown_requested && !m_preparing && !m_preparation_terminal_pending && !m_shutdown_published;
    if (!emit_prep && !emit_shutdown) return;
    m_terminal_scheduled = true;
    const QPointer<OnboardingOptionsModel> observer{this};
    m_post([observer] {
        if (!observer) return;
        if (observer->m_preparation_terminal_pending && !observer->m_preparation_published) {
            observer->m_preparation_published = true;
            observer->m_preparation_terminal_pending = false;
            const auto outcome = observer->preparationState();
            const bool success = observer->m_preparation_success;
            const QString error = observer->m_preparation_error;
            Q_EMIT observer->preparationStateChanged();
            if (!observer) return;
            Q_EMIT observer->nodePreparationFinished(outcome, error);
            if (!observer) return;
            Q_EMIT observer->nodePrepared(success, error);
            if (!observer) return;
        }
        observer->m_terminal_scheduled = false;
        if (observer->m_shutdown_requested && !observer->m_preparing && !observer->m_preparation_terminal_pending) {
            observer->publishShutdown();
        }
    });
}

void OnboardingOptionsModel::beginShutdown()
{
    if (std::exchange(m_shutdown_requested, true)) return;
    close();
    drainAll();
    if (m_preparing || m_preparation_terminal_pending) return;
    finishDrain();
}

void OnboardingOptionsModel::setPreviewPending(bool pending)
{
    const QPointer<OnboardingOptionsModel> observer{this};
    if (m_stopping || m_preview_pending == pending) return;
    m_preview_pending = pending;
    Q_EMIT validationPendingChanged();
    if (!observer || m_stopping) return;
    notifyCanFinish();
}

QString OnboardingOptionsModel::unpruneConsentKey() const
{
    return QString::number(m_core_settings.userRevision()) + QLatin1Char(':') + QString::number(m_path_revision);
}

void OnboardingOptionsModel::syncUnpruningConfirmed()
{
    const bool confirmed = unpruningConfirmed();
    if (m_last_unpruning_confirmed == confirmed) return;
    m_last_unpruning_confirmed = confirmed;
    Q_EMIT unpruningConfirmedChanged();
}

void OnboardingOptionsModel::confirmUnpruning()
{
    if (!m_stopping && !setupCommitPending() && !setupCommitted() && !setupPartial() && !setupUncertain()) {
        m_unprune_consent = unpruneConsentKey();
        const QPointer<OnboardingOptionsModel> observer{this};
        syncUnpruningConfirmed();
        if (!observer || m_stopping) return;
        notifyCanFinish();
    }
}

bool OnboardingOptionsModel::checksAvailable() const
{
    return !m_preparing && !setupCommitPending() && !setupCommitted() && !setupPartial() && !setupUncertain()
        && !m_stopping && !m_path_pending && m_core_settings.pruneTargetError().isEmpty()
        && !m_preview_pending && m_preview_error.isEmpty() && !m_storage_check_pending
        && m_storage_result_valid && m_storage_error_text.isEmpty() && m_storage_info.enough_for_selected;
}

void OnboardingOptionsModel::notifyCanFinish()
{
    const QPointer<OnboardingOptionsModel> observer{this};
    syncUnpruningConfirmed();
    if (!observer || m_stopping) return;
    m_check_passed = false;
    if (m_check_task && checksAvailable()) {
        const auto request = applyRequest();
        const auto argv = m_argv;
        const bool ipc = m_can_listen_ipc;
        const bool started = m_check_task->replace(
            [argv, ipc, request] {
                if (!argv) return QStringLiteral("The startup profile is unavailable.");
                return QmlOnboardingSettings::Preview(*argv, ipc, request.data_dir, &request).error;
            },
            [this](const QString& error) {
                if (m_stopping) return;
                const QPointer<OnboardingOptionsModel> guard{this};
                m_check_passed = error.isEmpty() && checksAvailable();
                if (m_setup_error != error) {
                    m_setup_error = error;
                    Q_EMIT setupCommitChanged();
                    if (!guard || m_stopping) return;
                }
                Q_EMIT canFinishChanged();
            },
            [this](std::exception_ptr) {
                if (m_stopping) return;
                const QPointer<OnboardingOptionsModel> guard{this};
                m_check_passed = false;
                m_setup_error = tr("Setup checks could not complete. Try again.");
                Q_EMIT setupCommitChanged();
                if (guard && !m_stopping) Q_EMIT canFinishChanged();
            });
        if (!started) {
            m_setup_error = tr("Setup checks could not start. Try again; nothing was saved.");
            Q_EMIT setupCommitChanged();
            if (!observer || m_stopping) return;
        }
    } else if (m_check_task) {
        m_check_task->discard();
    }
    Q_EMIT canFinishChanged();
}

void OnboardingOptionsModel::retrySetupChecks()
{
    if (m_stopping || setupCommitPending() || setupCommitted() || setupPartial() || setupUncertain()) return;
    const QPointer<OnboardingOptionsModel> observer{this};
    m_setup_error.clear();
    if (m_setup_commit->load() == SetupFailed) m_setup_commit->store(SetupIdle);
    Q_EMIT setupCommitChanged();
    if (!observer || m_stopping) return;
    notifyCanFinish();
}

void OnboardingOptionsModel::configureSettingsCommit(ArgsManager& args)
{
    m_profile_callbacks = {
        [&args](const auto& request) { return QmlOnboardingSettings::PersistProfile(args, request); },
        [&args](const auto& result) { return QmlOnboardingSettings::QueryProfile(args, result); },
        [&args](const auto& result) { return QmlOnboardingSettings::CompleteProfile(args, result); },
    };
}

void OnboardingOptionsModel::setSettingsCommitCallback(CommitCallback port)
{
    m_profile_callbacks.write = [port = std::move(port)](const auto& request) {
        const auto [success, error] = port(request);
        QmlOnboardingSettings::ProfileResult result;
        result.completed = success;
        result.replacement_written = success;
        result.directory_saved = success;
        result.cleanup_completed = success;
        result.error = error;
        return result;
    };
}

void OnboardingOptionsModel::finishCommit(QmlOnboardingSettings::ProfileResult result)
{
    const QPointer<OnboardingOptionsModel> observer{this};
    m_commit_pending = false;
    m_profile_result = std::move(result);
    m_setup_error = m_profile_result.error;
    if (!m_stopping && !m_profile_result.completed && !m_profile_result.replacement_written && !m_profile_result.uncertain) {
        m_check_passed = false;
        m_core_settings.setReadyToStart(true);
    }
    if (!observer) return;
    Q_EMIT setupCommitChanged();
    if (!observer) return;
    Q_EMIT canFinishChanged();
    if (!observer) return;
    if (!m_stopping && m_profile_result.completed) {
        Q_EMIT settingsCommitted();
    }
}

void OnboardingOptionsModel::commitSettings()
{
    if (!canFinish() || !m_commit_queue || !m_profile_callbacks.write) return;
    m_check_passed = false;
    m_commit_pending = true;
    m_setup_commit->store(SetupPending);
    m_setup_error.clear();
    const QPointer<OnboardingOptionsModel> observer{this};
    m_core_settings.setReadyToStart(false);
    if (!observer) return;

    const bool posted = m_commit_queue->post(
        [observer, post = m_post, status = m_setup_commit, request = applyRequest(),
         write = m_profile_callbacks.write]() mutable {
            QmlOnboardingSettings::ProfileResult result;
            try {
                result = write(request);
                status->store(result.completed ? SetupCommitted
                    : result.uncertain ? SetupUncertain : SetupFailed);
            } catch (const std::exception& e) {
                result.uncertain = true;
                result.error = QString::fromUtf8(e.what());
                status->store(SetupUncertain);
            } catch (...) {
                result.uncertain = true;
                result.error = QStringLiteral("The setup outcome could not be confirmed. Check setup before continuing.");
                status->store(SetupUncertain);
            }
            post([observer, result = std::move(result)]() mutable {
                if (observer) observer->finishCommit(std::move(result));
            });
        });
    if (!posted) {
        m_commit_pending = false;
        m_setup_commit->store(SetupFailed);
        m_setup_error = tr("Setup could not start. Your answers are kept.");
        m_core_settings.setReadyToStart(true);
    }
    if (!observer) return;
    Q_EMIT setupCommitChanged();
    if (observer) Q_EMIT canFinishChanged();
}

void OnboardingOptionsModel::querySetupOutcome()
{
    if (m_stopping || !setupUncertain() || setupCommitPending() || !m_commit_queue || !m_profile_callbacks.query) return;
    m_commit_pending = true;
    m_setup_commit->store(SetupPending);
    const QPointer<OnboardingOptionsModel> observer{this};
    const bool posted = m_commit_queue->post(
        [observer, post = m_post, status = m_setup_commit, prior = m_profile_result,
         query = m_profile_callbacks.query]() mutable {
            QmlOnboardingSettings::ProfileResult result = prior;
            try {
                result = query(prior);
                status->store(result.completed ? SetupCommitted
                    : result.uncertain ? SetupUncertain : SetupFailed);
            } catch (const std::exception& e) {
                result.uncertain = true;
                result.error = QString::fromUtf8(e.what());
                status->store(SetupUncertain);
            } catch (...) {
                result.uncertain = true;
                result.error = QStringLiteral("The setup outcome could not be confirmed. Check setup before continuing.");
                status->store(SetupUncertain);
            }
            post([observer, result = std::move(result)]() mutable {
                if (observer) observer->finishCommit(std::move(result));
            });
        });
    if (!posted) {
        m_commit_pending = false;
        m_setup_commit->store(SetupUncertain);
    }
    if (observer) Q_EMIT setupCommitChanged();
}

void OnboardingOptionsModel::completeSavedSetup()
{
    if (m_stopping || !setupPartial() || setupUncertain() || setupCommitPending() || !m_commit_queue || !m_profile_callbacks.complete) return;
    m_commit_pending = true;
    m_setup_commit->store(SetupPending);
    const QPointer<OnboardingOptionsModel> observer{this};
    const bool posted = m_commit_queue->post(
        [observer, post = m_post, status = m_setup_commit, prior = m_profile_result,
         complete = m_profile_callbacks.complete]() mutable {
            QmlOnboardingSettings::ProfileResult result = prior;
            try {
                result = complete(prior);
                status->store(result.completed ? SetupCommitted
                    : result.uncertain ? SetupUncertain : SetupFailed);
            } catch (const std::exception& e) {
                result.uncertain = true;
                result.error = QString::fromUtf8(e.what());
                status->store(SetupUncertain);
            } catch (...) {
                result.uncertain = true;
                result.error = QStringLiteral("The setup outcome could not be confirmed. Check setup before continuing.");
                status->store(SetupUncertain);
            }
            post([observer, result = std::move(result)]() mutable {
                if (observer) observer->finishCommit(std::move(result));
            });
        });
    if (!posted) {
        m_commit_pending = false;
        m_setup_commit->store(SetupFailed);
    }
    if (observer) Q_EMIT setupCommitChanged();
}

void OnboardingOptionsModel::prepareNode(ArgsManager& args, std::function<bool()> prepare_node)
{
    if (m_preparation_started) return;
    const QPointer<OnboardingOptionsModel> observer{this};
    const auto reject = [observer, post = m_post](const QString& error) {
        post([observer, error] {
            if (observer) Q_EMIT observer->nodePrepared(false, error);
        });
    };
    if (m_stopping) {
        reject(tr("The application is shutting down."));
        return;
    }
    if (setupCommitPending() || setupPartial() || setupUncertain()) {
        reject(tr("Finish the earlier setup step before preparing the node. It will not be repeated."));
        return;
    }
    if (!m_commit_queue || (!setupCommitted() && !canFinish())) {
        reject(tr("Finish or correct the staged storage input before preparing the node."));
        return;
    }

    const bool already_committed = setupCommitted();
    if (!already_committed) configureSettingsCommit(args);
    const auto request = applyRequest();
    const auto write = already_committed ? decltype(m_profile_callbacks.write){} : m_profile_callbacks.write;

    m_preparation_started = true;
    m_preparing = true;
    m_preparation_state->store(PreparationPending);
    m_stopping = true;
    ++m_path_revision;
    closeReaders();
    m_argv.reset();
    m_core_settings.close();
    if (!observer) return;

    const bool started = m_commit_queue->post(
        [observer, post = m_post, prep_state = m_preparation_state, setup_state = m_setup_commit,
         already_committed, request, write, prepare_node = std::move(prepare_node)]() mutable {
            bool success{false};
            QString error;
            if (!already_committed) {
                try {
                    const auto result = write(request);
                    setup_state->store(result.completed ? SetupCommitted
                        : result.uncertain ? SetupUncertain : SetupFailed);
                    if (!result.completed) {
                        prep_state->store(result.uncertain ? PreparationUncertain : PreparationFailed);
                        error = result.error;
                        post([observer, error] {
                            if (observer) observer->finishNodePreparation(false, error);
                        });
                        return;
                    }
                } catch (const std::exception& e) {
                    setup_state->store(SetupUncertain);
                    prep_state->store(PreparationUncertain);
                    error = QString::fromUtf8(e.what());
                    post([observer, error] {
                        if (observer) observer->finishNodePreparation(false, error);
                    });
                    return;
                } catch (...) {
                    setup_state->store(SetupUncertain);
                    prep_state->store(PreparationUncertain);
                    error = QStringLiteral("Unknown exception saving startup settings.");
                    post([observer, error] {
                        if (observer) observer->finishNodePreparation(false, error);
                    });
                    return;
                }
            }
            try {
                success = prepare_node();
                prep_state->store(success ? PreparationSucceeded : PreparationFailed);
            } catch (const std::exception& e) {
                prep_state->store(PreparationUncertain);
                error = QString::fromUtf8(e.what());
            } catch (...) {
                prep_state->store(PreparationUncertain);
                error = QStringLiteral("Unknown exception preparing the node.");
            }
            post([observer, success, error] {
                if (observer) observer->finishNodePreparation(success, error);
            });
        });

    if (!started) {
        m_preparation_state->store(PreparationFailed);
        finishNodePreparation(false, tr("The node could not start preparing. Your saved settings are kept; restart to continue."));
    }
    if (observer) Q_EMIT preparationStateChanged();
}

void OnboardingOptionsModel::finishNodePreparation(bool success, const QString& error)
{
    if (m_preparation_terminal_pending || m_preparation_published) return;
    m_preparing = false;
    m_preparation_terminal_pending = true;
    m_preparation_success = success;
    m_preparation_error = error;
    drainAll();
    finishDrain();
}

QString OnboardingOptionsModel::getDefaultDataDirString() const { return m_default_data_dir; }
QUrl OnboardingOptionsModel::getDefaultDataDirectory() const { return m_default_data_directory; }
QString OnboardingOptionsModel::getCustomDataDirString() const { return m_custom_datadir_display; }

QString OnboardingOptionsModel::validateCustomDataDir(const QString& path) const
{
    return path == m_path_source || path == m_data_dir ? m_preview_error : tr("The directory has not been checked.");
}

bool OnboardingOptionsModel::selectCustomDataDir(const QString& path)
{
    if (m_stopping || setupCommitPending() || setupCommitted() || setupPartial() || setupUncertain()) return false;
    if (!m_preview_task) return false;
    m_path_pending = true;
    m_preview_pending = true;
    const auto revision = ++m_path_revision;
    if (m_storage_task) m_storage_task->discard();
    if (m_check_task) m_check_task->discard();
    m_path_source = path;
    const QPointer<OnboardingOptionsModel> observer{this};
    m_core_settings.setReadyToStart(false);
    if (!observer || m_stopping || revision != m_path_revision) return false;
    m_core_settings.invalidatePreviewContext();
    auto fail_select = [observer, revision](std::exception_ptr) {
        if (!observer || observer->m_stopping || revision != observer->m_path_revision) return;
        observer->m_path_pending = false;
        observer->setPreviewError(tr("The selected directory could not be checked."));
        if (observer && !observer->m_stopping) observer->setPreviewPending(false);
    };
    const bool started = m_preview_task->replace(
        [path] {
            if (path.size() > 32768) throw std::length_error("Data directory path is too long");
            const auto normalized = QmlDataDir::NormalizeLocalPath(path);
            return std::pair{normalized, QmlDataDir::DisplayPath(normalized)};
        },
        [observer, revision](const std::pair<QString, QString>& result) {
            if (!observer || observer->m_stopping || revision != observer->m_path_revision) return;
            observer->m_path_pending = false;
            const auto& [normalized, display] = result;
            observer->m_custom_datadir_display = display;
            if (normalized.isEmpty()) {
                observer->setPreviewError(tr("Choose a data directory."));
                if (observer && !observer->m_stopping) observer->setPreviewPending(false);
                return;
            }
            observer->m_data_dir_source = QmlOnboardingSettings::DataDirSource::UserSelection;
            if (observer->m_custom_datadir_string != normalized) {
                observer->m_custom_datadir_string = normalized;
                Q_EMIT observer->customDataDirStringChanged(normalized);
            }
            if (observer && !observer->m_stopping && revision == observer->m_path_revision) {
                observer->setDataDir(normalized);
            }
        },
        fail_select);
    if (!started) {
        fail_select({});
        return false;
    }
    if (observer && !m_stopping) {
        Q_EMIT validationPendingChanged();
        if (observer && !m_stopping) notifyCanFinish();
    }
    return started;
}

void OnboardingOptionsModel::useDefaultDataDir()
{
    if (m_stopping || setupCommitPending() || setupCommitted() || setupPartial() || setupUncertain()) return;
    if (!m_preview_task) return;
    m_path_pending = true;
    m_preview_pending = true;
    const auto revision = ++m_path_revision;
    if (m_storage_task) m_storage_task->discard();
    if (m_check_task) m_check_task->discard();
    const QPointer<OnboardingOptionsModel> observer{this};
    m_core_settings.setReadyToStart(false);
    if (!observer || m_stopping || revision != m_path_revision) return;
    m_core_settings.invalidatePreviewContext();
    auto fail_default = [observer, revision](std::exception_ptr) {
        if (!observer || observer->m_stopping || revision != observer->m_path_revision) return;
        observer->m_path_pending = false;
        observer->setPreviewError(tr("The default directory could not be checked."));
        if (observer && !observer->m_stopping) observer->setPreviewPending(false);
    };
    const bool started = m_preview_task->replace(
        [] { return QmlDataDir::DefaultDataDirString(); },
        [observer, revision](const QString& path) {
            if (!observer || observer->m_stopping || revision != observer->m_path_revision) return;
            observer->m_path_pending = false;
            observer->m_path_source = path;
            observer->m_data_dir_source = QmlOnboardingSettings::DataDirSource::UserSelection;
            if (observer && !observer->m_stopping && revision == observer->m_path_revision) {
                observer->setDataDir(path);
            }
        },
        fail_default);
    if (!started) {
        fail_default({});
        return;
    }
    if (observer && !m_stopping) {
        Q_EMIT validationPendingChanged();
        if (observer && !m_stopping) notifyCanFinish();
    }
}

void OnboardingOptionsModel::setDataDir(const QString& canonical)
{
    if (m_stopping) return;
    const QPointer<OnboardingOptionsModel> observer{this};
    const auto revision = m_path_revision;
    if (canonical != m_data_dir) {
        m_data_dir = canonical;
        m_resolved_data_dir.clear();
        Q_EMIT dataDirChanged(m_data_dir);
    }
    if (observer && !m_stopping && revision == m_path_revision) refreshPreview();
}

void OnboardingOptionsModel::setPrune(bool prune) { m_core_settings.changePrune(prune); }
void OnboardingOptionsModel::setPruneSizeGB(int prune_size_gb) { m_core_settings.changePruneSizeGB(prune_size_gb); }
void OnboardingOptionsModel::setListen(bool listen) { m_core_settings.changeListen(listen); }
void OnboardingOptionsModel::setNatpmp(bool natpmp) { m_core_settings.changeNatpmp(natpmp); }
void OnboardingOptionsModel::setServer(bool server) { m_core_settings.changeServer(server); }
void OnboardingOptionsModel::setProxyEnabled(bool enabled) { m_core_settings.changeProxyEnabled(enabled); }
void OnboardingOptionsModel::setProxyAddress(const QString& address) { m_core_settings.changeProxyLocation(address); }
void OnboardingOptionsModel::setTorEnabled(bool enabled) { m_core_settings.changeTorEnabled(enabled); }
void OnboardingOptionsModel::setTorAddress(const QString& address) { m_core_settings.changeTorLocation(address); }
QString OnboardingOptionsModel::defaultProxyAddress() const { return m_core_settings.defaultProxyAddress(); }

bool OnboardingOptionsModel::saveProxySettings(bool proxy_enabled, const QString& proxy_address, bool tor_enabled, const QString& tor_address)
{
    if (m_stopping) return false;
    const QString trimmed_proxy = proxy_address.trimmed();
    const QString trimmed_tor = tor_address.trimmed();
    if (m_core_settings.canEdit(QStringLiteral("proxy")) && proxy_enabled) {
        const QString err = validateProxyLocation(trimmed_proxy);
        if (!err.isEmpty()) {
            m_proxy_save_error = err;
            Q_EMIT proxySaveChanged();
            Q_EMIT proxySaveFinished(false, err);
            return false;
        }
    }
    if (m_core_settings.canEdit(QStringLiteral("onion")) && tor_enabled) {
        const QString err = validateProxyLocation(trimmed_tor);
        if (!err.isEmpty()) {
            m_proxy_save_error = err;
            Q_EMIT proxySaveChanged();
            Q_EMIT proxySaveFinished(false, err);
            return false;
        }
    }
    const QPointer<OnboardingOptionsModel> observer{this};
    const bool accepted = m_core_settings.applyProxyPair(proxy_enabled, trimmed_proxy, tor_enabled, trimmed_tor);
    if (!observer || m_stopping) return accepted;
    m_proxy_save_error = accepted ? QString{} : tr("The proxy settings could not be applied.");
    Q_EMIT proxySaveChanged();
    if (observer && !m_stopping) Q_EMIT proxySaveFinished(accepted, m_proxy_save_error);
    return accepted;
}

int OnboardingOptionsModel::storageAvailableGB() const { return storageInfo().available_gb; }
QString OnboardingOptionsModel::storageAvailableText() const { return storageInfo().available_text; }
QString OnboardingOptionsModel::storageWarningText() const { return storageInfo().warning_text; }
int OnboardingOptionsModel::storageMinimumRequiredGB() const { return storageInfo().minimum_required_gb; }
int OnboardingOptionsModel::fullStorageRequiredGB() const { return storageInfo().full_required_gb; }
int OnboardingOptionsModel::prunedStorageRequiredGB() const { return storageInfo().pruned_required_gb; }
int OnboardingOptionsModel::selectedStorageRequiredGB() const { return storageInfo().selected_required_gb; }
bool OnboardingOptionsModel::storageEnoughForSelected() const { return storageInfo().enough_for_selected; }
bool OnboardingOptionsModel::storageEnoughForFull() const { return storageInfo().enough_for_full; }

int OnboardingOptionsModel::currentStorageChoice() const
{
    if (!existingProfile()) return -1;
    if (m_current_prune_target_mib == 0) return CoreSettingsModel::FullStorage;
    if (m_current_prune_target_mib == QmlCoreSettings::PruneGBToMiB(DEFAULT_PRUNE_TARGET_GB)) return CoreSettingsModel::ReducedStorage;
    return CoreSettingsModel::CustomStorage;
}

QString OnboardingOptionsModel::fullStorageAdvisory() const
{
    if (!existingProfile()) return {};
    QStringList lines;
    if (m_current_prune_target_mib > 0) lines << tr("May require downloading the full blockchain again.");
    const auto info = storageInfo();
    if (m_storage_result_valid && !m_storage_check_pending && info.available_gb < info.full_required_gb) {
        //: Advisory on the full-storage option. %1 is the estimated download size in GB; %2 is free disk space in GB. Existing blocks reduce the additional space needed.
        lines << tr("A full download needs about %1GB; %2GB available. Existing block data can be reused.").arg(info.full_required_gb).arg(info.available_gb);
    }
    return lines.join(QLatin1Char('\n'));
}

void OnboardingOptionsModel::requestStorageCheck()
{
    const QPointer<OnboardingOptionsModel> observer{this};
    if (m_stopping || !m_storage_task) return;
    const QString path = m_resolved_data_dir.isEmpty() ? m_data_dir : m_resolved_data_dir;
    m_storage_check_pending = true;
    emitStorageStatusChanged();
    if (!observer || m_stopping) return;
    const bool accepted = m_storage_task->replace(
        [path] { return QmlDataDir::CheckStorageSpace(path); },
        [this](const QmlDataDir::StorageSpaceResult& result) { applyStorageCheckResult(result); },
        [this](std::exception_ptr) {
            QmlDataDir::StorageSpaceResult result;
            result.message = tr("Available storage could not be checked.");
            applyStorageCheckResult(result);
        });
    if (!accepted && observer && !m_stopping) {
        QmlDataDir::StorageSpaceResult result;
        result.message = tr("Available storage could not be checked.");
        applyStorageCheckResult(result);
    }
}

void OnboardingOptionsModel::applyStorageCheckResult(const QmlDataDir::StorageSpaceResult& result)
{
    if (m_stopping) return;
    m_storage_check_pending = false;
    m_storage_result_valid = result.ok;
    m_storage_available_bytes = result.ok ? result.available_bytes : 0;
    m_storage_path_message = result.message;
    m_storage_error_text = result.ok ? QString{} : result.message;
    emitStorageStatusChanged();
}

void OnboardingOptionsModel::emitStorageStatusChanged()
{
    if (m_stopping) return;
    const QPointer<OnboardingOptionsModel> observer{this};
    const auto core_revision = m_core_settings.userRevision();
    auto state = storageState();
    const auto status = m_core_settings.statuses().value(QStringLiteral("prune")).toMap();
    const bool touched = m_core_settings.isTouched(QStringLiteral("prune")) && !m_prune_auto_recommended;
    const bool eligible = state.result_valid && state.error_text.isEmpty() && !state.existing_profile && !touched
        && status.value(QStringLiteral("canEdit"), true).toBool()
        && status.value(QStringLiteral("source")).toString() == QStringLiteral("default");
    const bool recommend = eligible && QmlOnboardingStorage::ShouldRecommendPrune(state);
    if (eligible) {
        state.prune = recommend;
        state.prune_size_gb = DEFAULT_PRUNE_TARGET_GB;
    }
    m_storage_info = QmlOnboardingStorage::Evaluate(state);
    if (eligible) {
        m_prune_auto_recommended = recommend;
        m_core_settings.changePruneRecommendation(recommend, DEFAULT_PRUNE_TARGET_GB, recommend, core_revision);
    }
    if (!observer || m_stopping) return;
    Q_EMIT storageStatusChanged();
    if (observer && !m_stopping) notifyCanFinish();
}

QmlOnboardingStorage::State OnboardingOptionsModel::storageState() const
{
    QmlOnboardingStorage::State state;
    state.check_pending = m_storage_check_pending;
    state.result_valid = m_storage_result_valid;
    state.available_bytes = m_storage_available_bytes;
    state.error_text = m_storage_error_text;
    state.assumed_blockchain_size_gb = m_assumed_blockchain_size;
    state.assumed_chainstate_size_gb = m_assumed_chainstate_size;
    state.prune = m_core_settings.values().prune;
    state.prune_size_gb = m_core_settings.values().prune_size_gb;
    state.existing_profile = m_profile.existing_profile;
    state.manual_pruning = state.prune && m_core_settings.values().prune_target_mib == 1;
    state.custom_manual_pruning = m_core_settings.customStorageTarget() == 1;
    state.custom_prune_size_gb = m_core_settings.customStorageSizeGB();
    return state;
}

QmlCoreSettings::Values OnboardingOptionsModel::coreValues() const
{
    return m_core_settings.values();
}

void OnboardingOptionsModel::setPreviewError(const QString& error)
{
    const QPointer<OnboardingOptionsModel> observer{this};
    if (m_stopping || error == m_preview_error) return;
    m_preview_error = error;
    Q_EMIT previewErrorChanged();
    if (!observer || m_stopping) return;
    notifyCanFinish();
}

void OnboardingOptionsModel::refreshPreview()
{
    const QPointer<OnboardingOptionsModel> observer{this};
    if (m_stopping) return;
    if (m_storage_task) m_storage_task->discard();
    if (m_check_task) m_check_task->discard();
    setPreviewPending(true);
    if (!observer || m_stopping) return;
    if (!m_path_pending) startPreview();
}

void OnboardingOptionsModel::startPreview()
{
    if (m_stopping || m_path_pending || !m_preview_task) return;
    const auto context = m_core_settings.previewContext();
    const QPointer<OnboardingOptionsModel> observer{this};
    auto fail_preview = [observer](std::exception_ptr) {
        if (!observer || observer->m_stopping) return;
        const QString error = tr("The selected directory could not be checked.");
        observer->setPreviewError(error);
        if (!observer || observer->m_stopping) return;
        observer->setPreviewPending(false);
        if (observer && !observer->m_stopping) Q_EMIT observer->dataDirSelectionFinished(false, error);
    };
    const bool started = m_preview_task->replace(
        [argv = m_argv, ipc = m_can_listen_ipc,
         selection = QmlOnboardingSettings::DataDirSelection{m_data_dir, m_data_dir_source}] {
            return QmlOnboardingSettings::Preview(*argv, ipc, selection);
        },
        [observer, context](const QmlOnboardingSettings::PreviewResult& preview) {
            if (!observer || observer->m_stopping) return;
            observer->applyPreview(preview, context);
        },
        fail_preview);
    if (!started) fail_preview({});
}

void OnboardingOptionsModel::applyPreview(const QmlOnboardingSettings::PreviewResult& preview, quint64 context)
{
    const QPointer<OnboardingOptionsModel> observer{this};
    if (m_stopping) return;
    if (!preview.ok) {
        setPreviewError(preview.error);
        if (!observer || m_stopping) return;
        setPreviewPending(false);
        if (observer && !observer->m_stopping) Q_EMIT dataDirSelectionFinished(false, preview.error);
        return;
    }

    const auto path_revision = m_path_revision;
    const int old_assumed_blockchain_size = m_assumed_blockchain_size;
    const int old_assumed_chainstate_size = m_assumed_chainstate_size;
    const bool old_existing_profile = m_profile.existing_profile;
    m_assumed_blockchain_size = preview.assumed_blockchain_size;
    m_assumed_chainstate_size = preview.assumed_chainstate_size;
    m_profile = preview.profile;
    m_resolved_data_dir = preview.resolved_data_dir;
    m_current_prune_target_mib = preview.prune_target_mib;
    const bool directory_changed = !m_choices_data_dir.isEmpty() && m_choices_data_dir != m_data_dir;
    m_choices_data_dir = m_data_dir;
    if (directory_changed) m_prune_auto_recommended = false;
    if (m_profile.existing_profile && m_prune_auto_recommended) {
        m_core_settings.changePruneRecommendation(preview.values.prune, preview.values.prune_size_gb, /*touched=*/false);
        if (!observer || m_stopping) return;
        m_prune_auto_recommended = false;
    }
    if (old_assumed_blockchain_size != m_assumed_blockchain_size || old_assumed_chainstate_size != m_assumed_chainstate_size) {
        Q_EMIT assumedSizesChanged();
        if (!observer || m_stopping) return;
        emitStorageStatusChanged();
        if (!observer || m_stopping) return;
    }
    if (old_existing_profile != m_profile.existing_profile) {
        emitStorageStatusChanged();
        if (!observer || m_stopping) return;
    }

    const bool accepted = m_core_settings.applyPreviewValuesPreservingTouched(
        preview.values, preview.core_setting_statuses, directory_changed, {}, context);
    if (!observer || m_stopping || path_revision != m_path_revision || (m_preview_task && m_preview_task->busy())) return;
    if (!accepted) {
        setPreviewError(tr("The settings preview could not be applied."));
        if (observer && !m_stopping) setPreviewPending(false);
        return;
    }
    m_core_settings.setReadyToStart(true);
    if (!observer || m_stopping) return;
    setPreviewError({});
    if (!observer || m_stopping) return;
    requestStorageCheck();
    if (!observer || m_stopping) return;
    setPreviewPending(false);
    if (observer && !m_stopping) Q_EMIT dataDirSelectionFinished(true, {});
}

QmlOnboardingSettings::ApplyRequest OnboardingOptionsModel::applyRequest() const
{
    return {{m_data_dir, m_data_dir_source}, m_core_settings.touchedSettings(), coreValues(), m_unprune_consent == unpruneConsentKey(), m_settings_namespace};
}
