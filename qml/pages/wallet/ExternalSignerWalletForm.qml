// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import org.bitcoincore.qt 1.0
import "../../components"

OnboardingView {
    id: root
    readonly property ExternalSignerWalletFields fieldsView: root.loadedChildView as ExternalSignerWalletFields
    objectName: "externalSignerWalletFormPage"
    showNavigationBar: false
    usesSharedNavigation: true

    property bool modalView: false
    property string defaultWalletName: ""
    // Whether the form offers to go back to the setup step, which it does
    // when that step was skipped on the way here.
    property bool canChangeSigner: false
    // Opened while the first check of the signer still runs. If that check
    // finds the command not responding, setup takes this form's place.
    property bool setupIfNotResponding: false
    property bool nameEdited: false
    readonly property WalletCreationModel editor: WalletCreationModel {
        creation: ApplicationModels.walletController ? ApplicationModels.walletController.creation : null
    }
    property WalletLifecycleOperation operation: editor ? editor.operation : null
    readonly property string nameError: editor ? editor.name.error : qsTr("Wallet creation is unavailable.")
    readonly property bool creatingWallet: operation && operation.busy
    readonly property bool canCreate: editor && editor.canCreate && !creatingWallet

    signal cancel()
    signal operationSubmitted(WalletLifecycleOperation operation)
    signal changeSignerRequested()
    signal setupNeeded()

    function submit() {
        if (!canCreate) return
        const accepted = editor.create("", "")
        if (accepted) operationSubmitted(accepted)
    }

    title: ""
    heading: qsTr("External signer wallet")
    readonly property SignerDiscoveryModel signers: ApplicationModels.signers
    readonly property string signerError: signers ? signers.error.message : ""
    readonly property string signerName: signers ? signers.uniqueSignerName : ""
    readonly property bool checking: signers !== null && (signers.pending || signers.saving)
    readonly property bool deviceReady: signers !== null && signers.status === SignerDiscoveryModel.Ready
    // No device is a step of connecting one, not an error.
    subheading: checking
        //: Shown on external signer wallet creation while HWI and the hardware wallet are being checked.
        ? qsTr("Checking your signer…")
        : signerError.length > 0 && signers.status !== SignerDiscoveryModel.NoDevice ? signerError
        : signerName.length > 0 ? qsTr("Connected signer: %1").arg(signerName)
        //: Shown on external signer wallet creation while HWI responds but no device is found.
        : qsTr("Connect and unlock your device, then check again.")
    maximumContentWidth: 800
    showBackButton: !creatingWallet && navigationStack && navigationStack.depth > 1
    showCloseButton: modalView && !creatingWallet
    primaryButtonText: creatingWallet ? qsTr("Creating…") : editor && editor.pendingValidation ? qsTr("Checking…") : qsTr("Create wallet")
    primaryButtonObjectName: "createExternalWalletButton"
    primaryButtonEnabled: canCreate
    // Only needed until a usable device is found. While a check runs the
    // subheading says so, and the button has nothing to offer.
    secondaryButtonText: root.deviceReady || root.checking ? ""
        //: Looks for the connected hardware wallet again during external signer wallet creation.
        : qsTr("Check again")
    secondaryButtonObjectName: "externalWalletCheckAgainButton"
    secondaryButtonEnabled: !root.creatingWallet && !root.checking && root.signers !== null && root.signers.canRefresh
    onCloseClicked: root.cancel()
    onPrimaryClicked: root.submit()
    onSecondaryClicked: if (root.signers) root.signers.refresh()

    // A finished check sends a command that doesn't respond back to setup,
    // or names the wallet after the device unless a name was already typed.
    onCheckingChanged: {
        if (checking) return
        if (setupIfNotResponding) {
            setupIfNotResponding = false
            if (!signers || !signers.commandResponding) {
                setupNeeded()
                return
            }
        }
        if (nameEdited || creatingWallet || !fieldsView || !signers) return
        fieldsView.walletName = signers.suggestedWalletName
        if (editor) editor.name.edit(signers.suggestedWalletName)
    }

    // The flow checked the signer, or started checking it, just before
    // showing this form.
    Component.onCompleted: {
        if (editor) {
            editor.chooseKind(WalletCreationModel.ExternalSigner)
            editor.name.edit(defaultWalletName)
        }
    }
    Component.onDestruction: if (editor) editor.discard()

    childView: ExternalSignerWalletFields {
        defaultWalletName: root.defaultWalletName
        nameError: root.nameError
        creatingWallet: root.creatingWallet
        operation: root.operation
        submissionError: root.editor ? root.editor.error.message : ""
        onNameInputEdited: function(value) {
            root.nameEdited = true
            if (root.editor) root.editor.name.edit(value)
        }
        canChangeSigner: root.canChangeSigner
        onChangeSignerRequested: root.changeSignerRequested()
    }

}
