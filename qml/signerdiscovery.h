// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_SIGNERDISCOVERY_H
#define BITCOIN_QML_SIGNERDISCOVERY_H
#include <QString>
#include <functional>
#include <vector>
class ArgsManager;
namespace interfaces { class Node; }
namespace signerdiscovery {
enum class Phase { Idle, Scheduled, Reading, ReadingWithPendingWork, Applying, Current, Failed, Stopping, Stopped };
// Values match SignerDiscoveryError::Code, which adds the GUI-only results.
enum class Error { None, Unconfigured, InvalidPath, Unavailable, Backend, InvalidResponse, Rejected, Timeout, ConfigurationChanged, Closed, Persistence,
    //! The signer command listed a device that reported an error, for example
    //! because it is locked. The command itself works.
    DeviceNotReady = 14 };
struct Configuration {
    QString command, id;
    bool editable{true};
    QString source;
    friend bool operator==(const Configuration&, const Configuration&) = default;
};
struct Device {
    // Core/HWI's eight-hex master fingerprint is a key-origin hint. Same-seed
    // replacement devices share it; it is neither a unique physical-device ID
    // nor a cryptographic wallet ID. This entry scopes the hint by config.
    QString id, name, fingerprint;
    bool available{true};
    friend bool operator==(const Device&, const Device&) = default;
};
struct Result {
    Configuration configuration;
    std::vector<Device> devices;
    Error error{Error::None};
    QString message;
    bool persisted{false}; // True is known successful persistence, never an inference from an exception.
    bool configuration_known{true};
};
struct Callbacks {
    std::function<Configuration()> configuration;
    std::function<std::vector<Device>(const Configuration&)> enumerate;
    std::function<Result(const QString&)> save;
    bool available{true};
};
// Public Node/RPC/configuration wrapper. No wallet implementation access.
Callbacks PublicCallbacks(interfaces::Node& node, ArgsManager& args);
Callbacks PersistentCallbacks(interfaces::Node& node);
/** Translate in the signer discovery context. */
QString Text(const char* text);
Result Failure(Error error, QString message, Configuration config = {});
QString NormalizeCommand(const QString& command);
QString PathError(const QString& command);
/** Guidance for an enumeration error that a listed device reported, or empty
 * when the command itself failed. Core names the command in such errors. */
QString DeviceError(const QString& error, const QString& command);
Result Discover(const Callbacks& callbacks);
void ValidateResult(Result& result);
} // namespace signerdiscovery
#endif // BITCOIN_QML_SIGNERDISCOVERY_H
