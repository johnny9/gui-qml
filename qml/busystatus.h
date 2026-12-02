// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_BUSYSTATUS_H
#define BITCOIN_QML_BUSYSTATUS_H

#include <QString>

struct BusyStatus {
    QString reason;
    bool cancelable{false};
};

#endif // BITCOIN_QML_BUSYSTATUS_H
