// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Layouts 1.15
import org.bitcoincore.qt 1.0
import "../../controls"

ColumnLayout {
    id: fields
    required property string defaultWalletName
    required property string nameError
    required property bool creatingWallet
    signal nameEdited()
    signal nameInputEdited(string value)
    property bool canChangeSigner: false
    signal changeSignerRequested()
    property WalletLifecycleOperation operation: null
    property string submissionError: ""
    property alias walletName: nameEntry.text
    property bool showOperationErrorDetails: false
    spacing: 20

    CoreText {
        Layout.fillWidth: true
        text: qsTr("This wallet stores public descriptors on this computer and uses your external signer for addresses and signing.")
        color: Theme.color.neutral7
        font: Theme.text.body.font
        wrap: true
        horizontalAlignment: Text.AlignLeft
    }

    LabeledTextField {
        id: nameEntry
        objectName: "externalWalletNameEntry"
        Layout.fillWidth: true
        label: qsTr("Wallet name")
        fieldObjectName: "externalWalletNameInput"
        placeholderText: qsTr("Eg. Hardware wallet...")
        text: fields.defaultWalletName
        supportingText: qsTr("You cannot change this later.")
        fieldSurface: true
        fieldBackgroundColor: Theme.color.neutral2
        enabled: true
        onTextEdited: {
            fields.nameEdited()
            fields.nameInputEdited(nameEntry.text)
        }
    }

    CoreText {
        objectName: "externalWalletNameError"
        Layout.fillWidth: true
        visible: text.length > 0
        text: fields.nameError.length > 0 ? fields.nameError : fields.submissionError.length > 0 ? fields.submissionError : fields.operation ? fields.operation.error.message : ""
        color: Theme.color.dangerText
        font: Theme.text.caption.font
        wrap: true
        horizontalAlignment: Text.AlignLeft
    }

    WalletLifecycleOperationWarnings {
        Layout.fillWidth: true
        operation: fields.operation
        summaryObjectName: "externalWalletWarningText"
    }

    // A working signer skips the setup step on the way here; this goes back
    // to it to pick another executable. Coming from setup, Back does that.
    LinkButton {
        objectName: "externalWalletChangeSignerButton"
        visible: fields.canChangeSigner
        //: Opens the external signer setup step from wallet naming, to choose another signer executable.
        text: qsTr("Change signer executable")
        enabled: !fields.creatingWallet && !(ApplicationModels.signers && ApplicationModels.signers.pending)
        onClicked: fields.changeSignerRequested()
    }

    LinkButton {
        objectName: "walletOperationErrorDetailsButton"
        visible: fields.nameError.length === 0 && operationErrorDetails.count > 0
        text: fields.showOperationErrorDetails ? qsTr("Hide error details") : qsTr("Show error details")
        onClicked: fields.showOperationErrorDetails = !fields.showOperationErrorDetails
    }

    ListView {
        id: operationErrorDetails
        objectName: "walletOperationErrorDetails"
        Layout.fillWidth: true
        Layout.preferredHeight: visible ? 120 : 0
        visible: fields.showOperationErrorDetails && fields.nameError.length === 0 && count > 0
        model: fields.operation ? fields.operation.errorDetails : null
        clip: true
        reuseItems: true
        cacheBuffer: 0
        delegate: CoreText {
            required property string content
            width: operationErrorDetails.width
            text: content
            textFormat: Text.PlainText
            font: Theme.text.caption.font
            horizontalAlignment: Text.AlignLeft
            wrapMode: Text.WordWrap
        }
    }
}
