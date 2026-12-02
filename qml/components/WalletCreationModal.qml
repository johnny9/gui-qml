// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import org.bitcoincore.qt 1.0
import "../controls"
import "../pages/wallet"

DialogPopup {
    id: root
    objectName: "walletCreationModal"
    signal finished(bool openActivity, WalletModel wallet)
    property bool onboardingEntry: false

    function openForOnboarding() {
        onboardingEntry = true
        open()
    }

    onClosed: onboardingEntry = false

    Connections {
        target: ApplicationModels.nodeModel
        function onShutdownRequestedChanged() {
            if (ApplicationModels.nodeModel.shutdownRequested) root.close()
        }
    }

    title: qsTr("Add wallet")
    sheet: true
    implicitWidth: 880
    implicitHeight: 820
    padding: 0
    horizontalPadding: 0
    closesOnPressOutside: false
    readonly property var flow: creationLoader.item
    readonly property bool backgroundDismissibleOperation: !!flow && !!flow.operation
        && (flow.importingWallet
            || (flow.operation.creationKind === WalletLifecycleOperation.WatchOnly
                && flow.operation.phase === WalletLifecycleOperation.SettingUp))
    // Short non-watch-only creations and result pages close only through their
    // own actions; long watch-only scans and restores can continue in the background.
    dismissible: !(!!flow && (((flow.creatingWallet || (flow.currentItem && flow.currentItem.creatingWallet))
            && !backgroundDismissibleOperation)
        || flow.readyPending
        || (flow.currentItem && (flow.currentItem.objectName === "walletCreationReadyPage"
            || flow.currentItem.objectName === "externalWalletCreatedPage"))))

    contentItem: Loader {
        id: creationLoader
        clip: true
        active: root.visible
        sourceComponent: WalletCreationFlow {
            modalView: true
            onboardingEntry: root.onboardingEntry
            onFinished: function(openActivity, wallet) {
                root.close()
                root.finished(openActivity, wallet)
            }
        }
    }
}
