// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_WALLETBUSY_H
#define BITCOIN_QML_WALLETBUSY_H

#include <qml/walletopening.h>

#include <QCoreApplication>
#include <QString>

namespace walletbusy {

inline QString ReasonFor(walletopening::BusyKind kind)
{
    switch (kind) {
    case walletopening::BusyKind::None: return {};
    case walletopening::BusyKind::Encrypting:
        return QCoreApplication::translate("WalletModel", "Encrypting wallet");
    case walletopening::BusyKind::WaitingForSigner:
        return QCoreApplication::translate("WalletModel", "Waiting for hardware signer");
    case walletopening::BusyKind::BackingUp:
        return QCoreApplication::translate("WalletModel", "Backing up wallet");
    }
    return {};
}

inline QString RefusalMessage(walletopening::BusyKind kind)
{
    switch (kind) {
    case walletopening::BusyKind::None: return {};
    case walletopening::BusyKind::Encrypting:
        return QCoreApplication::translate("WalletModel", "Wallet is encrypting. Try again when it finishes.");
    case walletopening::BusyKind::WaitingForSigner:
        return QCoreApplication::translate("WalletModel", "Wallet is waiting for hardware signer. Cancel or finish signing first.");
    case walletopening::BusyKind::BackingUp:
        return QCoreApplication::translate("WalletModel", "Wallet is backing up. Try again when it finishes.");
    }
    return {};
}

} // namespace walletbusy

#endif // BITCOIN_QML_WALLETBUSY_H
