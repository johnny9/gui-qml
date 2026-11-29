// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import org.bitcoincore.qt 1.0
import QtQuick.Layouts 1.15

import "../../controls"
import "../../components"

SettingsPage {
    id: root
    objectName: "externalSignerSettingsPage"
    title: qsTr("External signer")
    showBackButton: false

    // The settings editor saves the path with the other settings; the
    // discovery checks it. Without an editor the discovery saves it too.
    property SettingsEditorModel editor: null
    readonly property SettingsEntryModel signerEntry: editor ? editor.entry("signer") : null
    readonly property SignerDiscoveryModel discovery: ApplicationModels.signers
    readonly property bool editorSaving: editor !== null && (editor.phase === SettingsEditorModel.Checking || editor.phase === SettingsEditorModel.Saving)

    PageHeading {
        objectName: "externalSignerIntroduction"
        Layout.fillWidth: true
        //: Introduction of the external signer settings page.
        description: qsTr("Connect a hardware wallet or another external signing tool. Creating an external signer wallet needs exactly one connected device.")
    }

    ExternalSignerPathSection {
        id: pathSection
        objectName: "externalSignerPathSection"
        Layout.fillWidth: true
        //: Title of the field for the external signer executable, such as HWI.
        title: qsTr("Signer executable")
        pathText: root.signerEntry ? root.signerEntry.text : discovery ? discovery.editedPath : ""
        editable: root.signerEntry ? root.signerEntry.editable && !root.editorSaving
            : discovery !== null && discovery.configurationKnown && discovery.editable && !discovery.saving
        edited: root.signerEntry ? root.signerEntry.dirty || (discovery !== null && root.signerEntry.text !== discovery.effectivePath)
            : discovery !== null && discovery.editedPath !== discovery.effectivePath
        saving: root.editorSaving || (discovery !== null && discovery.saving)
        inputPending: root.editor !== null && root.editor.inputPending
        pathError: root.signerEntry ? root.signerEntry.error || (root.editor ? root.editor.error : "")
            : discovery ? discovery.editError.message : ""
        infoText: discovery && discovery.configurationSource === "CommandLine"
            //: Shown under the signer path when -signer was given on the command line.
            ? qsTr("Set by command line. Remove the override to edit it here.") : ""
        onPathEdited: function(text) {
            if (root.signerEntry) root.signerEntry.editText(text)
            else if (root.discovery) root.discovery.editPath(text)
        }
        // Saving the signer setting checks the saved path.
        onCheckRequested: {
            if (root.signerEntry && root.signerEntry.dirty) root.editor.save()
            else if (root.discovery) root.discovery.check()
        }
    }

    // Under the results it acts on, where wallet creation's setup step has
    // its check button.
    PrimaryButton {
        objectName: "externalSignerCheckDeviceButton"
        Layout.alignment: Qt.AlignRight
        horizontalPadding: Theme.space.xl
        text: pathSection.checking
            //: Check device button while the signer command and the device are being checked.
            ? qsTr("Checking…")
            //: Button that saves the signer path and checks the command and the connected device.
            : qsTr("Check device")
        enabled: pathSection.canCheck
        onClicked: pathSection.check()
    }

    // The page shows the last result until a check is asked for. It only
    // creates the shared signer model when nothing has yet.
    Component.onCompleted: if (!root.discovery) ApplicationModels.walletController.creation.refreshSigners()
}
