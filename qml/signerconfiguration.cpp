// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/signerdiscovery.h>
#include <QCoreApplication>
#include <QFileInfo>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTextDocument>
#include <QUrl>
#include <utility>
namespace signerdiscovery {
QString Text(const char* text) { return QCoreApplication::translate("SignerDiscoveryModel", text); }
Result Failure(Error error, QString message, Configuration config) { const bool known = !config.id.isEmpty(); return {std::move(config), {}, error, std::move(message), false, known}; }
QString NormalizeCommand(const QString& value)
{
    const auto trimmed = value.trimmed(); const QUrl url{trimmed};
    return url.isLocalFile() ? url.toLocalFile() : trimmed;
}
QString PathError(const QString& command)
{
    if (command.size() > 32768) return Text("The signer command is too long.");
    if (command.isEmpty()) return {};
    if (command.contains(QChar{0})) return Text("The signer command contains an invalid character.");
    // Pinned Core splits on spaces/tabs without shell quoting or expansion.
    // Validate the executable Core will actually invoke, including PATH lookup.
    QString executable = command.section(QRegularExpression{QStringLiteral("[ \\t]")}, 0, 0);
    if (executable.startsWith(QLatin1Char('"')) || executable.startsWith(QLatin1Char('\''))) return Text("This Core version does not support a quoted signer executable path.");
    if (!executable.contains(QLatin1Char('/')) && !executable.contains(QLatin1Char('\\'))) executable = QStandardPaths::findExecutable(executable);
    if (executable.isEmpty()) return Text("The signer executable was not found in PATH.");
    const QFileInfo info{executable};
    if (!info.exists()) return QCoreApplication::translate("SettingsModel", "The configured signer path does not exist.");
    if (!info.isFile()) return QCoreApplication::translate("SettingsModel", "The configured signer path is not a file.");
    if (!info.isExecutable()) return QCoreApplication::translate("SettingsModel", "The configured signer path is not executable.");
    return {};
}
QString DeviceError(const QString& error, const QString& command)
{
    // ExternalSigner::Enumerate() names the command in errors about an entry
    // of the signer list it printed. Other errors mean no list was printed.
    const QString prefix{QLatin1Char('\'') + command + QStringLiteral("' ")};
    if (command.isEmpty() || !error.startsWith(prefix)) return {};
    const QString detail{error.mid(prefix.size())};
    if (detail.startsWith(QStringLiteral("error: "))) {
        // The reason is the signer tool's own text. Text that may read as
        // markup is left out rather than shown.
        const QString reason{detail.mid(7).trimmed()};
        //: %1 is the reason given by the external signer tool, for example "Device is locked".
        if (!reason.isEmpty() && !Qt::mightBeRichText(reason)) return Text("Your device isn't ready: %1").arg(reason);
    }
    if (detail == QStringLiteral("error") || detail.startsWith(QStringLiteral("error: "))) {
        //: The external signer tool reported an error for the connected hardware wallet without saying why.
        return Text("Your device isn't ready. Unlock it, then check again.");
    }
    if (detail == QStringLiteral("received invalid response, missing signer fingerprint")) {
        //: The connected hardware wallet did not report its fingerprint, usually because it is locked.
        return Text("Your device didn't share its fingerprint. Unlock it, then check again.");
    }
    return {};
}
} // namespace signerdiscovery
