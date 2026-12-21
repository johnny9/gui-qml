// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_QTLOGHANDLER_H
#define BITCOIN_QML_QTLOGHANDLER_H

#include <QByteArray>
#include <QLoggingCategory>
#include <QString>

#include <cstddef>
#include <functional>

namespace qtlog {

enum class Stage { Startup, Main };

struct Callbacks {
    std::function<size_t(const QByteArray&)> stderr_write;
    std::function<bool()> stderr_flush;
    std::function<void(const QString&)> core_debug;
    std::function<void(const QString&)> core_info;
    std::function<bool(const QString&)> benign_font_warning;
};

/** Thread-safe synchronous Qt log router.
 * Fatal messages and non-debug startup messages write directly to stderr;
 * normal runtime messages route to Core's thread-safe logger. */
bool Dispatch(QtMsgType type, const QMessageLogContext& context, const QString& message,
              Stage stage, const Callbacks& callbacks);

} // namespace qtlog

#endif // BITCOIN_QML_QTLOGHANDLER_H
