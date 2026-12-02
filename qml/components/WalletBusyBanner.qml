// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import org.bitcoincore.qt 1.0
import "../controls"

InfoBanner {
    id: root
    property WalletModel wallet: null
    property bool suppressed: false
    property string fallbackMessage: ""

    readonly property string resolvedMessage: {
        if (root.wallet !== null && root.wallet.busy && root.wallet.busyReason.length > 0) {
            return root.wallet.busyReason
        }
        return root.fallbackMessage
    }

    visible: !root.suppressed && root.resolvedMessage.length > 0
    message: root.resolvedMessage
}
