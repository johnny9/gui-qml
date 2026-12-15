// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/core_settings_model.h>

#include <common/settings.h>
#include <qml/guiconstants.h>
#include <univalue.h>

#include <QPointer>

#include <array>
#include <utility>

namespace {
QmlCoreSettings::Change Observe(const QmlCoreSettings::Session& session)
{
    QmlCoreSettings::Change change;
    change.before = change.after = session.values();
    change.before_statuses = change.after_statuses = session.statuses();
    change.accepted = true;
    return change;
}
} // namespace

CoreSettingEntryModel::CoreSettingEntryModel(QString key, CoreSettingsModel& model, QObject* parent)
    : QObject{parent}
    , m_key{std::move(key)}
    , m_model{model}
{
}

QVariant CoreSettingEntryModel::value() const
{
    const QmlCoreSettings::Values& values = m_model.values();
    if (m_key == QStringLiteral("listen")) return values.listen;
    if (m_key == QStringLiteral("natpmp")) return values.natpmp;
    if (m_key == QStringLiteral("server")) return values.server;
    if (m_key == QStringLiteral("prune")) return values.prune_size_gb;
    if (m_key == QStringLiteral("proxy")) return values.proxy_address;
    if (m_key == QStringLiteral("onion")) return values.tor_address;
    return {};
}

void CoreSettingEntryModel::setValue(const QVariant& value)
{
    const auto type = value.metaType().id();
    if (m_key == QStringLiteral("listen") && type == QMetaType::Bool) {
        m_model.changeListen(value.toBool());
    } else if (m_key == QStringLiteral("natpmp") && type == QMetaType::Bool) {
        m_model.changeNatpmp(value.toBool());
    } else if (m_key == QStringLiteral("server") && type == QMetaType::Bool) {
        m_model.changeServer(value.toBool());
    } else if (m_key == QStringLiteral("prune")
               && (type == QMetaType::Int || type == QMetaType::Double || type == QMetaType::UInt
                   || type == QMetaType::LongLong || type == QMetaType::ULongLong)) {
        m_model.changePruneSizeGB(value.toInt());
    } else if (m_key == QStringLiteral("proxy") && type == QMetaType::QString) {
        m_model.changeProxyLocation(value.toString());
    } else if (m_key == QStringLiteral("onion") && type == QMetaType::QString) {
        m_model.changeTorLocation(value.toString());
    }
}

bool CoreSettingEntryModel::enabled() const
{
    const QmlCoreSettings::Values& values = m_model.values();
    if (m_key == QStringLiteral("listen")) return values.listen;
    if (m_key == QStringLiteral("natpmp")) return values.natpmp;
    if (m_key == QStringLiteral("server")) return values.server;
    if (m_key == QStringLiteral("prune")) return values.prune;
    if (m_key == QStringLiteral("proxy")) return values.proxy_enabled;
    if (m_key == QStringLiteral("onion")) return values.tor_enabled;
    return false;
}

void CoreSettingEntryModel::setEnabled(bool enabled)
{
    if (m_key == QStringLiteral("listen")) {
        m_model.changeListen(enabled);
    } else if (m_key == QStringLiteral("natpmp")) {
        m_model.changeNatpmp(enabled);
    } else if (m_key == QStringLiteral("server")) {
        m_model.changeServer(enabled);
    } else if (m_key == QStringLiteral("prune")) {
        m_model.changePrune(enabled);
    } else if (m_key == QStringLiteral("proxy")) {
        m_model.changeProxyEnabled(enabled);
    } else if (m_key == QStringLiteral("onion")) {
        m_model.changeTorEnabled(enabled);
    }
}

QString CoreSettingEntryModel::address() const
{
    const QmlCoreSettings::Values& values = m_model.values();
    if (m_key == QStringLiteral("proxy")) return values.proxy_address;
    if (m_key == QStringLiteral("onion")) return values.tor_address;
    return {};
}

void CoreSettingEntryModel::setAddress(const QString& address)
{
    if (m_key == QStringLiteral("proxy")) m_model.changeProxyLocation(address);
    else if (m_key == QStringLiteral("onion")) m_model.changeTorLocation(address);
}

QVariantMap CoreSettingEntryModel::status() const
{
    return m_model.status(m_key);
}

bool CoreSettingEntryModel::canEdit() const
{
    return m_model.canEdit(m_key);
}

QString CoreSettingEntryModel::infoText() const
{
    return status().value(QStringLiteral("infoText")).toString();
}

bool CoreSettingEntryModel::createsGuiOverride() const
{
    return status().value(QStringLiteral("createsGuiOverride")).toBool();
}

QString CoreSettingEntryModel::defaultAddress() const
{
    return m_model.defaultProxyAddress();
}

CoreSettingsModel::CoreSettingsModel(QObject* parent)
    : QObject{parent}
{
}

CoreSettingsModel::CoreSettingsModel(QmlCoreSettings::Values values, QmlCoreSettings::StatusSnapshot statuses,
                                     QObject* parent)
    : QObject{parent}
    , m_session{std::move(values), std::move(statuses.values)}
{
}

CoreSettingsModel::~CoreSettingsModel()
{
    close();
}

void CoreSettingsModel::close()
{
    m_stopping = true;
    ++m_context;
}

void CoreSettingsModel::setReadyToStart(bool ready)
{
    if (m_stopping || m_ready_to_start == ready) return;
    m_ready_to_start = ready;
    notifyStatusesChanged();
}

QVariantMap CoreSettingsModel::status(const QString& key) const
{
    return m_session.statuses().value(key).toMap();
}

bool CoreSettingsModel::canEdit(const QString& name) const
{
    return !m_stopping && m_ready_to_start && m_session.canEdit(name);
}

CoreSettingsModel::StorageChoice CoreSettingsModel::storageChoice() const
{
    const auto target = QmlCoreSettings::PruneSetting(m_session.values()).getInt<int64_t>();
    if (target == 0) return FullStorage;
    if (target == QmlCoreSettings::PruneGBToMiB(DEFAULT_PRUNE_TARGET_GB)) return ReducedStorage;
    return CustomStorage;
}

QString CoreSettingsModel::customStorageDescription() const
{
    const int64_t target = m_session.customPruneTarget();
    if (target == 1) return QObject::tr("Manual pruning. No automatic block storage limit is enforced.");
    if (target > 1) return QObject::tr("Storing recent blocks up to %1 MiB.").arg(target);
    return {};
}

int CoreSettingsModel::customStorageSizeGB() const
{
    const int64_t target = m_session.customPruneTarget();
    return target > 1 ? QmlCoreSettings::PruneMiBToGB(target) : 0;
}

QObject* CoreSettingsModel::entry(const QString& key)
{
    return ensureEntry(key);
}

void CoreSettingsModel::chooseStorage(StorageChoice choice)
{
    if (choice < FullStorage || choice > CustomStorage) return;
    mutate(ChangeOrigin::User, [choice](QmlCoreSettings::Session& session) {
        return session.chooseStorage(static_cast<QmlCoreSettings::StorageChoice>(choice));
    });
}

void CoreSettingsModel::discardPruneInput()
{
    mutate(ChangeOrigin::User, [](QmlCoreSettings::Session& session) { return session.discardPruneInput(); });
}

void CoreSettingsModel::markTouched(const QString& name)
{
    if (!m_stopping) m_session.markTouched(name);
}

void CoreSettingsModel::clearTouched(const QString& name)
{
    if (!m_stopping) m_session.clearTouched(name);
}

void CoreSettingsModel::clearTouchedSettings()
{
    if (!m_stopping) m_session.clearTouchedSettings();
}

void CoreSettingsModel::setTouchedSettings(const QSet<QString>& touched)
{
    if (!m_stopping) m_session.setTouchedSettings(touched);
}

void CoreSettingsModel::setStatuses(const QmlCoreSettings::StatusSnapshot& statuses)
{
    if (m_stopping || statuses.values == m_session.statuses()) return;
    m_session.setStatuses(statuses.values);
    notifyStatusesChanged();
}

bool CoreSettingsModel::changeListen(bool value)
{
    return mutate(ChangeOrigin::User, [value](QmlCoreSettings::Session& session) {
        auto change = session.changeListen(value);
        if (!change.accepted && session.canEdit(QStringLiteral("listen")) && session.values().listen == value) change.accepted = true;
        return change;
    });
}

bool CoreSettingsModel::changeNatpmp(bool value)
{
    return mutate(ChangeOrigin::User, [value](QmlCoreSettings::Session& session) {
        auto change = session.changeNatpmp(value);
        if (!change.accepted && session.canEdit(QStringLiteral("natpmp")) && session.values().natpmp == value) change.accepted = true;
        return change;
    });
}

bool CoreSettingsModel::changeServer(bool value)
{
    return mutate(ChangeOrigin::User, [value](QmlCoreSettings::Session& session) {
        auto change = session.changeServer(value);
        if (!change.accepted && session.canEdit(QStringLiteral("server")) && session.values().server == value) change.accepted = true;
        return change;
    });
}

bool CoreSettingsModel::changePrune(bool value)
{
    return mutate(ChangeOrigin::User, [value](QmlCoreSettings::Session& session) {
        auto change = session.changePrune(value);
        if (!change.accepted && session.canEdit(QStringLiteral("prune")) && session.values().prune == value) change.accepted = true;
        return change;
    });
}

bool CoreSettingsModel::changePruneSizeGB(int value)
{
    return mutate(ChangeOrigin::User, [value](QmlCoreSettings::Session& session) {
        auto change = session.changePruneSizeGB(value);
        if (!change.accepted && session.canEdit(QStringLiteral("prune")) && session.values().prune_size_gb == value) change.accepted = true;
        return change;
    });
}

bool CoreSettingsModel::changePruneTargetText(const QString& text)
{
    const QString bounded = text.left(65);
    return mutate(ChangeOrigin::User, [bounded](QmlCoreSettings::Session& session) {
        return session.changePruneTargetText(bounded);
    });
}

bool CoreSettingsModel::changeProxyEnabled(bool value)
{
    return mutate(ChangeOrigin::User, [value](QmlCoreSettings::Session& session) {
        auto change = session.changeProxyEnabled(value);
        if (!change.accepted && session.canEdit(QStringLiteral("proxy")) && session.values().proxy_enabled == value) change.accepted = true;
        return change;
    });
}

bool CoreSettingsModel::changeTorEnabled(bool value)
{
    return mutate(ChangeOrigin::User, [value](QmlCoreSettings::Session& session) {
        auto change = session.changeTorEnabled(value);
        if (!change.accepted && session.canEdit(QStringLiteral("onion")) && session.values().tor_enabled == value) change.accepted = true;
        return change;
    });
}

bool CoreSettingsModel::changeProxyLocation(const QString& value)
{
    return mutate(ChangeOrigin::User, [value](QmlCoreSettings::Session& session) {
        return session.changeProxyLocation(value);
    });
}

bool CoreSettingsModel::changeTorLocation(const QString& value)
{
    return mutate(ChangeOrigin::User, [value](QmlCoreSettings::Session& session) {
        return session.changeTorLocation(value);
    });
}

bool CoreSettingsModel::applyProxyPair(bool proxy_enabled, const QString& proxy_address,
                                       bool tor_enabled, const QString& tor_address)
{
    return mutate(ChangeOrigin::User, [proxy_enabled, proxy_address, tor_enabled, tor_address](QmlCoreSettings::Session& session) {
        auto change = Observe(session);
        auto candidate = session;
        if (candidate.canEdit(QStringLiteral("proxy"))) {
            const QString trimmed = proxy_address.trimmed();
            const bool changed = proxy_enabled != candidate.values().proxy_enabled
                || (proxy_enabled && trimmed != candidate.values().proxy_address.trimmed());
            if (changed) {
                if (candidate.validateProxyLocation(trimmed).isEmpty()) candidate.changeProxyLocation(trimmed);
                candidate.changeProxyEnabled(proxy_enabled);
            }
        }
        if (candidate.canEdit(QStringLiteral("onion"))) {
            const QString trimmed = tor_address.trimmed();
            const bool changed = tor_enabled != candidate.values().tor_enabled
                || (tor_enabled && trimmed != candidate.values().tor_address.trimmed());
            if (changed) {
                if (candidate.validateProxyLocation(trimmed).isEmpty()) candidate.changeTorLocation(trimmed);
                candidate.changeTorEnabled(tor_enabled);
            }
        }
        session = std::move(candidate);
        change.accepted = true;
        change.after = session.values();
        change.after_statuses = session.statuses();
        return change;
    });
}

bool CoreSettingsModel::changePruneRecommendation(bool prune, int size, bool touched,
                                                  std::optional<quint64> expected_user)
{
    return mutate(ChangeOrigin::Recommendation, [prune, size, touched](QmlCoreSettings::Session& session) {
        return session.changePruneRecommendation(prune, size, touched);
    }, expected_user);
}

bool CoreSettingsModel::applyPreviewValuesPreservingTouched(const QmlCoreSettings::Values& values,
                                                            const QmlCoreSettings::StatusSnapshot& statuses,
                                                            bool reset_touched,
                                                            std::optional<quint64> expected_user,
                                                            std::optional<quint64> expected_context)
{
    return mutate(ChangeOrigin::Preview, [values, statuses, reset_touched](QmlCoreSettings::Session& session) {
        if (reset_touched) session.clearTouchedSettings();
        return session.applyPreviewValuesPreservingTouched(values, statuses.values);
    }, expected_user, expected_context);
}

bool CoreSettingsModel::mutate(ChangeOrigin origin, const Mutation& mutation,
                               std::optional<quint64> expected_user,
                               std::optional<quint64> expected_context)
{
    if (m_stopping || (origin == ChangeOrigin::User && !m_ready_to_start)) return false;
    if (expected_context && m_context != *expected_context) return false;
    if (expected_user && m_user_revision != *expected_user) return false;

    const QPointer<CoreSettingsModel> observer{this};
    auto candidate = m_session;
    const QmlCoreSettings::Change change = mutation(candidate);

    if (change.accepted && m_before_change) {
        const auto before = m_before_change;
        before(origin);
        if (!observer || m_stopping) return false;
    }

    m_session = std::move(candidate);
    if (origin == ChangeOrigin::User && change.accepted) ++m_user_revision;

    notifyChange(change);
    if (!observer || m_stopping) return change.accepted;

    if (change.accepted && m_after_change) {
        const auto after = m_after_change;
        after(change, origin);
        if (!observer || m_stopping) return change.accepted;
    }

    Q_EMIT operationChanged();
    return change.accepted;
}

CoreSettingEntryModel* CoreSettingsModel::ensureEntry(const QString& key)
{
    if (key != QStringLiteral("listen") && key != QStringLiteral("natpmp") && key != QStringLiteral("server")
        && key != QStringLiteral("prune") && key != QStringLiteral("proxy") && key != QStringLiteral("onion")) {
        return nullptr;
    }
    if (CoreSettingEntryModel* existing = m_entries.value(key)) return existing;
    auto* entry = new CoreSettingEntryModel{key, *this, this};
    m_entries.insert(key, entry);
    return entry;
}

void CoreSettingsModel::notifyStatusesChanged()
{
    const QPointer<CoreSettingsModel> observer{this};
    Q_EMIT statusesChanged();
    if (!observer || m_stopping) return;
    for (const auto& key : {QStringLiteral("listen"), QStringLiteral("natpmp"), QStringLiteral("server"),
                            QStringLiteral("prune"), QStringLiteral("proxy"), QStringLiteral("onion")}) {
        if (auto* entry = m_entries.value(key)) Q_EMIT entry->statusChanged();
        if (!observer || m_stopping) return;
    }
}

void CoreSettingsModel::notifyChange(const QmlCoreSettings::Change& change)
{
    const QPointer<CoreSettingsModel> observer{this};
    if (QmlCoreSettings::StatusesChanged(change)) {
        notifyStatusesChanged();
        if (!observer || m_stopping) return;
    }
    const std::array<unsigned, 6> notices = {
        unsigned(QmlCoreSettings::ListenChanged(change) ? 3 : 0),
        unsigned(QmlCoreSettings::NatpmpChanged(change) ? 3 : 0),
        unsigned(QmlCoreSettings::ServerChanged(change) ? 3 : 0),
        unsigned((QmlCoreSettings::PruneChanged(change) ? 2 : 0) | (QmlCoreSettings::PruneSizeGBChanged(change) ? 1 : 0)),
        unsigned((QmlCoreSettings::ProxyEnabledChanged(change) ? 2 : 0) | (QmlCoreSettings::ProxyAddressChanged(change) ? 5 : 0)),
        unsigned((QmlCoreSettings::TorEnabledChanged(change) ? 2 : 0) | (QmlCoreSettings::TorAddressChanged(change) ? 5 : 0)),
    };
    int row{0};
    for (const auto& key : {QStringLiteral("listen"), QStringLiteral("natpmp"), QStringLiteral("server"),
                            QStringLiteral("prune"), QStringLiteral("proxy"), QStringLiteral("onion")}) {
        auto* entry = m_entries.value(key);
        unsigned notice = notices[row++];
        if (!entry) continue;
        if (!change.accepted && (change.setting_name.isEmpty() || change.setting_name == key)) notice |= 7;
        if (notice & 1) { Q_EMIT entry->valueChanged(); if (!observer || m_stopping) return; }
        if (notice & 2) { Q_EMIT entry->enabledChanged(); if (!observer || m_stopping) return; }
        if (notice & 4) { Q_EMIT entry->addressChanged(); if (!observer || m_stopping) return; }
    }
}
