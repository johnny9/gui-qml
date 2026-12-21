// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/signerdiscovery.h>
#include <QRegularExpression>
#include <QSet>
#include <exception>
#include <stdexcept>
#include <utility>
namespace signerdiscovery {
Result Discover(const Callbacks& callbacks)
{
    Configuration config;
    try {
        if (!callbacks.available || !callbacks.configuration || !callbacks.enumerate) return Failure(Error::Unavailable, Text("Signer discovery is unavailable in this build."));
        config = callbacks.configuration();
        if (config.source == QStringLiteral("UnavailableCommandLine")) return Failure(Error::Unavailable, Text("The effective command-line signer is unavailable with the current configuration."), config);
        if (const auto error = PathError(config.command); !error.isEmpty()) return Failure(Error::InvalidPath, error, config);
        if (config.command.isEmpty()) return Failure(Error::Unconfigured, config.editable ? Text("Set an external signer path in Wallet settings first.") : Text("The signer is disabled by command line. Restart without the signer override to configure it here."), config);
        auto devices = callbacks.enumerate(config);
        const auto actual = callbacks.configuration();
        if (actual != config) return Failure(Error::ConfigurationChanged, Text("The signer configuration changed during discovery. Check again."), actual);
        return {config, std::move(devices), Error::None, {}};
    } catch (const std::invalid_argument& error) { return Failure(Error::InvalidResponse, QString::fromUtf8(error.what()).left(4096), config); }
    catch (const std::length_error& error) { return Failure(Error::InvalidResponse, QString::fromUtf8(error.what()).left(4096), config); }
    catch (const std::exception& error) {
        const auto message = QString::fromUtf8(error.what()).left(4096);
        if (const auto guidance = DeviceError(message, config.command); !guidance.isEmpty()) return Failure(Error::DeviceNotReady, guidance, config);
        return Failure(Error::Backend, message, config);
    }
    catch (...) { return Failure(Error::Backend, Text("The signer check failed with an unknown error."), config); }
}

void ValidateResult(Result& result)
{
    if (result.devices.size() > 16 || result.configuration.command.size() > 32769 ||
        result.configuration.id.size() > 128 || result.configuration.source.size() > 64) {
        result.configuration.command = result.configuration.command.left(32769);
        result.configuration.id = result.configuration.id.left(128);
        result.configuration.source = result.configuration.source.left(64);
        result = Failure(Error::InvalidResponse, Text("The signer result exceeds its size limit."), result.configuration);
    }
    QSet<QString> seen;
    const QRegularExpression hex_fingerprint{QStringLiteral("^[0-9a-fA-F]{8}$")};
    for (const auto& device : result.devices) {
        if (device.id.isEmpty() || device.id.size() > 128 || device.name.size() > 4096 ||
            device.fingerprint.size() != 8 ||
            device.id != result.configuration.id + QLatin1Char(':') + device.fingerprint.toLower() ||
            !hex_fingerprint.match(device.fingerprint).hasMatch() ||
            seen.contains(device.id)) {
            result = Failure(Error::InvalidResponse, Text("The signer returned an invalid or duplicate fingerprint."), result.configuration);
            break;
        }
        seen.insert(device.id);
    }
    result.message = result.message.left(4096);
}
} // namespace signerdiscovery
