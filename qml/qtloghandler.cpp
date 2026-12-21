// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/qtloghandler.h>

#include <mutex>

namespace qtlog {
namespace {
std::mutex& StderrMutex()
{
    static std::mutex mutex;
    return mutex;
}
} // namespace

bool Dispatch(QtMsgType type, const QMessageLogContext& context, const QString& message,
              Stage stage, const Callbacks& callbacks)
{
    if (type == QtFatalMsg || (stage == Stage::Startup && type != QtDebugMsg)) {
        const QByteArray formatted = qFormatLogMessage(type, context, message).toUtf8() + '\n';
        std::lock_guard lock{StderrMutex()};
        if (!callbacks.stderr_write || !callbacks.stderr_flush) return false;
        const size_t written = callbacks.stderr_write(formatted);
        const bool flushed = callbacks.stderr_flush();
        return written == static_cast<size_t>(formatted.size()) && flushed;
    }

    if (type == QtDebugMsg
        || (type == QtWarningMsg && callbacks.benign_font_warning && callbacks.benign_font_warning(message))) {
        if (!callbacks.core_debug) return false;
        callbacks.core_debug(message);
        return true;
    }

    if (!callbacks.core_info) return false;
    callbacks.core_info(message);
    return true;
}

} // namespace qtlog
