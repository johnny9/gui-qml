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
    // The restore the dialog shows when it opens: one still running, or a
    // finished one whose result the user asked to see.
    property WalletLifecycleOperation entryOperation: null

    function openForOnboarding() {
        onboardingEntry = true
        open()
    }

    function openForRestore(operation: WalletLifecycleOperation) {
        entryOperation = operation
        open()
    }

    onAboutToShow: if (!entryOperation) entryOperation = ApplicationModels.walletController.creation.restoring
    onClosed: {
        onboardingEntry = false
        entryOperation = null
    }

    title: qsTr("Add wallet")
    sheet: true
    implicitWidth: 880
    implicitHeight: 820
    padding: 0
    horizontalPadding: 0
    closesOnPressOutside: false
    readonly property var flow: creationLoader.item
    // Work in progress and result pages close only through their own actions.
    // A restore continues in the background, so its progress can close.
    dismissible: !(!!flow && ((flow.creatingWallet && !flow.importingWallet) || flow.readyPending ||
        (flow.currentItem && flow.currentItem.creatingWallet) ||
        (flow.currentItem && (flow.currentItem.objectName === "walletCreationReadyPage"
            || flow.currentItem.objectName === "externalWalletCreatedPage"))))

    contentItem: Loader {
        id: creationLoader
        clip: true
        active: root.visible
        sourceComponent: WalletCreationFlow {
            modalView: true
            onboardingEntry: root.onboardingEntry
            operation: root.entryOperation
            onFinished: function(openActivity, wallet) {
                root.close()
                root.finished(openActivity, wallet)
            }
        }
    }
}
