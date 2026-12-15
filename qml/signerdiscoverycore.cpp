// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/signerdiscovery.h>
#include <bitcoin-build-config.h> // IWYU pragma: keep
#include <qml/core_settings.h>
#include <qml/effectivesettings.h>
#include <common/args.h>
#include <common/settings.h>
#include <interfaces/node.h>
#include <univalue.h>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QRegularExpression>
#include <QSet>
#include <exception>
#include <stdexcept>
#include <utility>
namespace signerdiscovery {
namespace {
QString Identity(const QString& command) { return QString::fromLatin1(QCryptographicHash::hash(command.toUtf8(), QCryptographicHash::Sha256).toHex()); }
Configuration Config(QString command, bool editable, QString source)
{
    if (command.size() > 32768) command = QString(32769, QChar::ReplacementCharacter);
    return {command, Identity(command), editable, std::move(source)};
}
QString Command(const common::SettingsValue& value)
{
    // Core owns parsing/allocation of its settings value. Bound the app's
    // conversion before creating UTF-16 data or a GUI update.
    if (value.isStr() && value.get_str().size() > 131072) return QString(32769, QChar::ReplacementCharacter);
    return QString::fromStdString(SettingToString(value).value_or(""));
}
std::vector<Device> Enumerate(interfaces::Node& node, const Configuration& config)
{
    // The public RPC exposes the fingerprint omitted by ExternalSigner::getName.
    UniValue response;
    try { response = node.executeRpc("enumeratesigners", UniValue{UniValue::VARR}, ""); }
    catch (const UniValue& error) {
        const auto& message = error.find_value("message");
        throw std::runtime_error(message.isStr() ? message.get_str().substr(0, 4096) : "The signer RPC failed.");
    }
    const auto& signers = response.find_value("signers");
    if (!signers.isArray() || signers.size() > 16) throw std::length_error("The signer response exceeds the device limit or is not an array.");
    std::vector<Device> devices;
    QSet<QString> seen;
    for (const auto& value : signers.getValues()) {
        const auto& fp = value.find_value("fingerprint"); const auto& name = value.find_value("name");
        if (!fp.isStr() || !name.isStr() || fp.get_str().size() != 8 || name.get_str().size() > 4096) throw std::invalid_argument("The signer returned an invalid fingerprint or name.");
        const auto fingerprint = QString::fromStdString(fp.get_str()).toLower();
        static const QRegularExpression hex{QStringLiteral("^[0-9a-f]{8}$")};
        if (!hex.match(fingerprint).hasMatch() || seen.contains(fingerprint)) throw std::invalid_argument("The signer response contains an invalid or duplicate fingerprint.");
        seen.insert(fingerprint);
        devices.push_back({config.id + QLatin1Char(':') + fingerprint, QString::fromStdString(name.get_str()), fingerprint, true});
    }
    return devices;
}
}
Callbacks PersistentCallbacks(interfaces::Node& node)
{
    Callbacks callbacks;
    callbacks.configuration = [&node] {
        if (node.isSettingIgnored("signer")) return Config({}, false, QStringLiteral("UnavailableCommandLine"));
        return Config(Command(node.getPersistentSetting("signer")), true, QStringLiteral("Persistent"));
    };
    callbacks.enumerate = [&node](const Configuration& config) { return Enumerate(node, config); };
    return callbacks;
}
Callbacks PublicCallbacks(interfaces::Node& node, ArgsManager& args)
{
    auto callbacks = PersistentCallbacks(node);
#ifndef ENABLE_EXTERNAL_SIGNER
    callbacks.available = false;
#endif
    callbacks.configuration = [&node, &args] {
        const std::lock_guard lock{QmlCoreSettings::SettingsWriterMutex()};
        const auto value = QmlCoreSettings::DisplaySettingValue(node, args, QStringLiteral("signer"));
        const auto status = QmlCoreSettings::CoreSettingStatus(args, QStringLiteral("signer"));
        const bool editable = status.value(QStringLiteral("canEdit")).toBool();
        const QString raw_source = status.value(QStringLiteral("source")).toString();
        const QString source = raw_source == QStringLiteral("command_line") ? QStringLiteral("CommandLine")
            : !editable ? QStringLiteral("Disabled")
            : raw_source == QStringLiteral("bitcoin_conf") ? QStringLiteral("Configuration")
            : QStringLiteral("Persistent");
        return Config(Command(value), editable, source);
    };
    callbacks.save = [&node, &args, configuration = callbacks.configuration, available = callbacks.available](const QString& input) -> Result {
        const std::lock_guard lock{QmlCoreSettings::SettingsWriterMutex()};
        Configuration current;
        try { current = configuration(); } catch (...) { return Failure(Error::Unavailable, Text("The effective signer configuration could not be read. No setting was changed.")); }
        if (!available) return Failure(Error::Unavailable, Text("External signer support is unavailable in this build."), current);
        if (!current.editable) {
            const QString msg = current.source == QStringLiteral("CommandLine")
                ? Text("The signer is set by command line and cannot be edited here.")
                : Text("Persistent settings are disabled for this profile.");
            return Failure(Error::Unavailable, msg, current);
        }
        if (input.size() > 32768) return Failure(Error::InvalidPath, Text("The signer command is too long."), current);
        const auto command = NormalizeCommand(input);
        if (const auto error = PathError(command); !error.isEmpty()) return Failure(Error::InvalidPath, error, current);
        // Write empty string (not null) on clear so clearing overrides any
        // bitcoin.conf signer= entry instead of falling back to it.
        const common::SettingsValue value{command.toStdString()};
        QString persisted_command;
        try {
            persisted_command = Command(node.getPersistentSetting("signer"));
        } catch (...) {
            return Failure(Error::Unavailable, Text("The saved signer configuration could not be read. No setting was changed."), current);
        }
        const auto snapshot = effectivesettings::Read(args);
        if (!snapshot.ready || !snapshot.persistence_available)
            return Failure(Error::Persistence, snapshot.error.isEmpty() ? Text("The saved settings are unavailable or disabled.") : snapshot.error, current);
        if (persisted_command != command || current.command != command) {
            bool configuration_changed{false};
            QString write_error;
            const bool saved = QmlCoreSettings::WriteRwSettings(args, {QStringLiteral("signer")}, [&] {
                if (configuration().id != current.id) {
                    configuration_changed = true;
                    return false;
                }
                return QmlCoreSettings::WriteCoreSettingOverride(args, QStringLiteral("signer"), value);
            }, &write_error);
            if (!saved) {
                return Failure(configuration_changed ? Error::ConfigurationChanged : Error::Persistence, write_error, current);
            }
        }
        QString runtime_error;
        try {
            node.forceSetting("signer", value);
            return {configuration(), {}, Error::None, {}, true, true};
        } catch (const std::exception& error) {
            runtime_error = QString::fromUtf8(error.what()).left(4096);
        } catch (...) {
            runtime_error = Text("Unable to apply the signer setting.");
        }
        auto result = Failure(Error::Persistence,
            Text("The signer setting was saved, but its runtime update could not be confirmed. Refresh the effective configuration before retrying.") + QLatin1Char(' ') + runtime_error,
            current);
        result.persisted = true;
        result.configuration_known = false;
        try {
            result.configuration = configuration();
            result.configuration_known = true;
        } catch (...) {
            // Retain the known/unknown state established by the persistence result.
        }
        return result;
    };
    return callbacks;
}
} // namespace signerdiscovery
