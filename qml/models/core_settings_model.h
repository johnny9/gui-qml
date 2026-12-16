// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_MODELS_CORE_SETTINGS_MODEL_H
#define BITCOIN_QML_MODELS_CORE_SETTINGS_MODEL_H

#include <qml/core_settings.h>

#include <QHash>
#include <QObject>
#include <QString>
#include <QVariant>
#include <QVariantMap>

#include <cstdint>
#include <functional>
#include <optional>

class CoreSettingsModel;

class CoreSettingEntryModel : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString key READ key CONSTANT)
    Q_PROPERTY(QVariant value READ value WRITE setValue NOTIFY valueChanged)
    Q_PROPERTY(bool enabled READ enabled WRITE setEnabled NOTIFY enabledChanged)
    Q_PROPERTY(QString address READ address WRITE setAddress NOTIFY addressChanged)
    Q_PROPERTY(QVariantMap status READ status NOTIFY statusChanged)
    Q_PROPERTY(bool canEdit READ canEdit NOTIFY statusChanged)
    Q_PROPERTY(QString infoText READ infoText NOTIFY statusChanged)

public:
    CoreSettingEntryModel(QString key, CoreSettingsModel& model, QObject* parent = nullptr);

    QString key() const { return m_key; }
    QVariant value() const;
    void setValue(const QVariant& value);
    bool enabled() const;
    void setEnabled(bool enabled);
    QString address() const;
    void setAddress(const QString& address);
    QVariantMap status() const;
    bool canEdit() const;
    QString infoText() const;
    bool createsGuiOverride() const;

    Q_INVOKABLE QString defaultAddress() const;

Q_SIGNALS:
    void valueChanged();
    void enabledChanged();
    void addressChanged();
    void statusChanged();

private:
    QString m_key;
    CoreSettingsModel& m_model;
};

// Synchronous GUI-thread draft state for pre-init onboarding Core settings.
// All off-GUI work (preview, storage checks, profile persistence) is owned by
// OnboardingOptionsModel and onboarding::Service.
class CoreSettingsModel : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool pending READ pending CONSTANT)
    Q_PROPERTY(StorageChoice storageChoice READ storageChoice NOTIFY operationChanged)
    Q_PROPERTY(bool showCustomStorage READ showCustomStorage NOTIFY operationChanged)
    Q_PROPERTY(QString customStorageDescription READ customStorageDescription NOTIFY operationChanged)
    Q_PROPERTY(int customStorageSizeGB READ customStorageSizeGB NOTIFY operationChanged)

public:
    enum StorageChoice { FullStorage, ReducedStorage, CustomStorage };
    Q_ENUM(StorageChoice)
    enum class ChangeOrigin { User, Preview, Recommendation };
    using BeforeChangeHandler = std::function<void(ChangeOrigin)>;
    using AfterChangeHandler = std::function<void(const QmlCoreSettings::Change&, ChangeOrigin)>;

    explicit CoreSettingsModel(QObject* parent = nullptr);
    explicit CoreSettingsModel(QmlCoreSettings::Values values, QmlCoreSettings::StatusSnapshot statuses = {},
                               QObject* parent = nullptr);
    ~CoreSettingsModel() override;

    void close();
    bool uiOpen() const { return !m_stopping; }
    void setReadyToStart(bool ready);
    bool pending() const { return false; }

    quint64 userRevision() const { return m_user_revision; }
    quint64 previewContext() const { return m_context; }
    void invalidatePreviewContext() { ++m_context; }

    Q_INVOKABLE QObject* entry(const QString& key);
    Q_INVOKABLE QVariantMap status(const QString& key) const;
    Q_INVOKABLE void chooseStorage(StorageChoice choice);
    Q_INVOKABLE void discardPruneInput();

    const QmlCoreSettings::Values& values() const { return m_session.values(); }
    const QSet<QString>& touchedSettings() const { return m_session.touchedSettings(); }
    QVariantMap statuses() const { return m_session.statuses(); }
    bool canEdit(const QString& name) const;
    bool isTouched(const QString& name) const { return m_session.isTouched(name); }
    void markTouched(const QString& name);
    void clearTouched(const QString& name);
    void clearTouchedSettings();
    void setTouchedSettings(const QSet<QString>& touched);
    void setStatuses(const QmlCoreSettings::StatusSnapshot& statuses);

    QString defaultProxyAddress() const { return m_session.defaultProxyAddress(); }
    QString pruneTargetText() const { return m_session.pruneTargetText(); }
    QString pruneTargetError() const { return m_session.pruneTargetError(); }
    StorageChoice storageChoice() const;
    bool showCustomStorage() const { return m_session.customPruneTarget() > 0; }
    QString customStorageDescription() const;
    int64_t customStorageTarget() const { return m_session.customPruneTarget(); }
    int customStorageSizeGB() const;

    bool changeListen(bool value);
    bool changeNatpmp(bool value);
    bool changeServer(bool value);
    bool changePrune(bool value);
    bool changePruneSizeGB(int value);
    bool changePruneTargetText(const QString& text);
    bool changeProxyEnabled(bool value);
    bool changeTorEnabled(bool value);
    bool changeProxyLocation(const QString& value);
    bool changeTorLocation(const QString& value);
    bool applyProxyPair(bool proxy_enabled, const QString& proxy_address, bool tor_enabled, const QString& tor_address);
    bool changePruneRecommendation(bool prune, int size, bool touched, std::optional<quint64> expected_user = {});
    bool applyPreviewValuesPreservingTouched(const QmlCoreSettings::Values& values,
                                             const QmlCoreSettings::StatusSnapshot& statuses,
                                             bool reset_touched = false,
                                             std::optional<quint64> expected_user = {},
                                             std::optional<quint64> expected_context = {});

    void setBeforeChangeHandler(BeforeChangeHandler handler) { m_before_change = std::move(handler); }
    void setAfterChangeHandler(AfterChangeHandler handler) { m_after_change = std::move(handler); }

Q_SIGNALS:
    void statusesChanged();
    void operationChanged();

private:
    friend class CoreSettingEntryModel;
    using Mutation = std::function<QmlCoreSettings::Change(QmlCoreSettings::Session&)>;

    bool mutate(ChangeOrigin origin, const Mutation& mutation,
                std::optional<quint64> expected_user = {},
                std::optional<quint64> expected_context = {});
    CoreSettingEntryModel* ensureEntry(const QString& key);
    void notifyChange(const QmlCoreSettings::Change& change);
    void notifyStatusesChanged();

    QmlCoreSettings::Session m_session;
    QHash<QString, CoreSettingEntryModel*> m_entries;
    BeforeChangeHandler m_before_change;
    AfterChangeHandler m_after_change;
    quint64 m_user_revision{0};
    quint64 m_context{0};
    bool m_ready_to_start{true};
    bool m_stopping{false};
};

#endif // BITCOIN_QML_MODELS_CORE_SETTINGS_MODEL_H
