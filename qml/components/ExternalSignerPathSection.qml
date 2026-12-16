// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Layouts 1.15
import org.bitcoincore.qt 1.0

import "../controls"

// The signer path and what checking it found. Whether the signer command
// responds and whether a device was found are separate results: a working
// HWI with no device connected needs a different fix than a broken path.
// Checks run only when asked: the check button or Return in the field.
FormSection {
    id: root

    // Prefix for the objectNames of the rows, so two instances stay apart.
    property string namePrefix: "externalSigner"
    //: Title of the file dialog for choosing the external signer executable, such as HWI.
    property string pathDialogTitle: qsTr("Select signer executable")
    property SignerDiscoveryModel discovery: ApplicationModels.signers
    readonly property string pathText: discovery ? discovery.editedPath : ""
    readonly property bool editable: discovery !== null && discovery.configurationKnown && discovery.editable && !discovery.saving
    readonly property bool edited: discovery !== null && discovery.editedPath !== discovery.effectivePath
    readonly property bool saving: discovery !== null && discovery.saving
    readonly property string pathError: discovery ? discovery.editError.message : ""
    readonly property string infoText: {
        if (!discovery) return ""
        if (discovery.configurationSource === "CommandLine") {
            //: Shown under the signer path when -signer was given on the command line.
            return qsTr("Set by command line. Remove the override to edit it here.")
        }
        if (discovery.configurationSource === "Configuration") {
            //: Shown under the signer path when signer= came from bitcoin.conf.
            return qsTr("Loaded from bitcoin.conf. Changing this saves a GUI override in settings.json.")
        }
        if (discovery.configurationSource === "Disabled") {
            //: Shown under the signer path when persistent settings are disabled (-nosettings).
            return qsTr("Persistent settings are disabled for this profile.")
        }
        return ""
    }

    // The field and Browse share one height, which grows with larger text
    // so neither label outgrows its control.
    readonly property int controlHeight: Math.round(Theme.size.control * Math.max(1, Theme.textScale))
    // A result describes the path it ran with: an edited path has none yet.
    readonly property int status: discovery === null ? SignerDiscoveryModel.NotSet
        : saving || discovery.pending ? SignerDiscoveryModel.Checking
        : edited ? SignerDiscoveryModel.NotChecked : discovery.status
    readonly property bool checking: status === SignerDiscoveryModel.Checking
    readonly property bool commandResponding: status === SignerDiscoveryModel.NoDevice || status === SignerDiscoveryModel.DeviceNotReady
        || status === SignerDiscoveryModel.MultipleDevices || status === SignerDiscoveryModel.Ready
    readonly property bool deviceReady: status === SignerDiscoveryModel.Ready
    // A path set on the command line can't be saved, but can still be checked.
    readonly property bool canCheck: discovery !== null && !checking && pathError.length === 0
        && pathText.trim().length > 0 && (edited ? editable : discovery.canRefresh)
    readonly property bool canClear: discovery !== null && !checking && editable
        && (discovery.effectivePath.length > 0 || pathText.trim().length > 0)
    readonly property string resultText: discovery && (status === SignerDiscoveryModel.NotResponding
        || status === SignerDiscoveryModel.DeviceNotReady || status === SignerDiscoveryModel.MultipleDevices) ? discovery.error.message : ""

    // The status icons' images pad their shapes differently: the cross fills
    // its image, the check and the alert leave a wide margin. Each gets the
    // box that shows its shape at the cross's size.
    readonly property int statusIconSize: 18
    function statusIconBox(source) {
        if (source.indexOf("check") >= 0) return Math.round(root.statusIconSize / 0.56)
        if (source.indexOf("alert-filled") >= 0) return Math.round(root.statusIconSize / 0.6)
        return root.statusIconSize
    }

    function check() {
        if (root.canCheck) root.discovery.check()
    }

    function clear() {
        if (root.canClear) root.discovery.clear()
    }

    // A long path scrolls to its end after editing; show where it starts
    // whenever it isn't being edited.
    function showPathStart() {
        if (!pathInput.field.activeFocus) pathInput.field.cursorPosition = 0
    }

    Component.onCompleted: root.showPathStart()
    onPathTextChanged: root.showPathStart()

    Connections {
        target: pathInput.field
        function onActiveFocusChanged() { root.showPathStart() }
    }

    AppFileDialog {
        id: pathDialog
        objectName: root.namePrefix + "PathDialog"
        title: root.pathDialogTitle
        fileMode: AppFileDialog.OpenFile
        // Browse opens where the last chosen signer is.
        property url lastFolder
        currentFolder: lastFolder
        onAccepted: {
            if (selectedFile.toString().length === 0 || !root.discovery) return
            lastFolder = ApplicationModels.walletController.names.folderUrlOfFile(selectedFile)
            // The discovery turns the chosen file into its local path. Choosing
            // fills in the path; checking it is a separate step.
            root.discovery.editPath(selectedFile.toString())
        }
    }

    FormRow {
        objectName: root.namePrefix + "PathRow"
        Layout.fillWidth: true
        // A check saves and runs the path it started with, so the path
        // stays as it is until the result is in.
        enabled: root.editable && !root.checking
        bodySpacing: 0
        // Browse sits beside the field it fills, at the same height.
        bodyItem: RowLayout {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            spacing: Theme.space.m

            LabeledTextField {
                id: pathInput
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                Layout.alignment: Qt.AlignTop
                // The section title is the visible label.
                accessibleName: root.title
                fieldObjectName: root.namePrefix + "PathInput"
                fieldHeight: root.controlHeight
                fieldBackgroundColor: Theme.color.surface(root.surfaceLevel + 2)
                fieldTextStyle: Theme.text.monoDescription
                text: root.pathText
                maximumLength: 32769
                // An example path, not an instruction: the section title names the field.
                placeholderText: Qt.platform.os === "windows"
                    //: Example path shown in the empty signer executable field on Windows. Keep it a file path.
                    ? qsTr("C:\\Downloads\\hwi.exe")
                    : Qt.platform.os === "osx"
                        //: Example path shown in the empty signer executable field on macOS. Keep it a file path.
                        ? qsTr("/Users/you/Downloads/hwi")
                        //: Example path shown in the empty signer executable field on Linux. Keep it a file path.
                        : qsTr("/home/you/Downloads/hwi")
                errorText: root.pathError
                supportingText: root.infoText
                onTextEdited: function(text) { if (root.discovery) root.discovery.editPath(text) }
                onAccepted: root.check()
            }

            NeutralButton {
                objectName: root.namePrefix + "BrowseButton"
                Layout.alignment: Qt.AlignTop
                Layout.preferredHeight: root.controlHeight
                surfaceLevel: root.surfaceLevel + 1
                //: Opens a file dialog to choose the external signer executable.
                text: qsTr("Browse…")
                enabled: root.editable
                onClicked: pathDialog.open()
            }
        }
    }

    ValueRow {
        objectName: root.namePrefix + "CommandRow"
        Layout.fillWidth: true
        showDivider: deviceRow.visible
        //: Title of the row showing whether the configured external signer command (such as HWI) runs and answers.
        title: qsTr("Signer command")
        value: {
            switch (root.status) {
            //: Signer command status: no signer path is configured.
            case SignerDiscoveryModel.NotSet: return qsTr("Not set")
            //: Signer command status while the signer command and the device are being checked.
            case SignerDiscoveryModel.Checking: return qsTr("Checking…")
            //: Signer command status: the path was edited, or has not been checked yet.
            case SignerDiscoveryModel.NotChecked: return qsTr("Not checked")
            //: Signer command status: the command could not run or did not return a list of devices.
            case SignerDiscoveryModel.NotResponding: return qsTr("Not responding")
            //: Signer command status: the command ran and returned a list of devices.
            default: return qsTr("Responding")
            }
        }
        valueIconSource: root.commandResponding ? "image://images/check"
            : root.status === SignerDiscoveryModel.NotResponding ? "image://images/cross-circle-filled" : ""
        valueIconSize: root.statusIconBox(valueIconSource.toString())
        valueIconColor: root.commandResponding ? Theme.color.successText : Theme.color.dangerText
        errorText: root.status === SignerDiscoveryModel.NotResponding ? root.resultText : ""
    }

    ValueRow {
        id: deviceRow
        objectName: root.namePrefix + "DeviceRow"
        Layout.fillWidth: true
        visible: root.commandResponding
        showDivider: false
        //: Title of the row showing which hardware device the external signer command found.
        title: qsTr("Device")
        value: {
            switch (root.status) {
            case SignerDiscoveryModel.Ready:
                return root.discovery.uniqueSignerName.length > 0
                    ? root.discovery.uniqueSignerName
                    //: Device status: one device was found, but it did not report a name.
                    : qsTr("Found")
            //: Device status: more than one hardware device is connected; only one can be used.
            case SignerDiscoveryModel.MultipleDevices: return qsTr("More than one")
            //: Device status: a device was found but cannot be used yet, for example because it is locked.
            case SignerDiscoveryModel.DeviceNotReady: return qsTr("Not ready")
            //: Device status: the signer command works but found no device.
            default: return qsTr("None found")
            }
        }
        // A missing, locked or extra device is fixed at the device, not in
        // the path, so it reads as guidance with a warning, not as an error.
        valueIconSource: root.deviceReady ? "image://images/check" : "image://images/alert-filled"
        valueIconSize: root.statusIconBox(valueIconSource.toString())
        valueIconColor: root.deviceReady ? Theme.color.successText : Theme.color.warningIcon
        supportingText: {
            if (root.deviceReady) return ""
            if (root.resultText.length > 0) return root.resultText
            //: Shown when the external signer command works but no hardware device was found.
            return qsTr("Connect and unlock your device, then check again.")
        }
    }
}
