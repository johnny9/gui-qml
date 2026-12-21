// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_NODELIFECYCLE_H
#define BITCOIN_QML_NODELIFECYCLE_H

#include <QObject>

namespace nodelifecycle {
Q_NAMESPACE
enum class Phase { Constructed, Initializing, Ready, StartupFailed, Stopping, Draining, Stopped, Fatal };
Q_ENUM_NS(Phase)
} // namespace nodelifecycle

#endif // BITCOIN_QML_NODELIFECYCLE_H
