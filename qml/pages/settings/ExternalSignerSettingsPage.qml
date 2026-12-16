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

    readonly property SignerDiscoveryModel discovery: ApplicationModels.signers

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
    }

    // Under the results it acts on, where wallet creation's setup step has
    // its check button.
    RowLayout {
        Layout.alignment: Qt.AlignRight
        spacing: Theme.space.m

        NeutralButton {
            objectName: "externalSignerClearButton"
            visible: pathSection.canClear
            buttonSize: NeutralButton.Large
            //: Button that clears the configured external signer path.
            text: qsTr("Clear")
            onClicked: pathSection.clear()
        }

        PrimaryButton {
            objectName: "externalSignerCheckDeviceButton"
            horizontalPadding: Theme.space.xl
            text: pathSection.checking
                //: Check device button while the signer command and the device are being checked.
                ? qsTr("Checking…")
                //: Button that saves the signer path and checks the command and the connected device.
                : qsTr("Check device")
            enabled: pathSection.canCheck
            onClicked: pathSection.check()
        }
    }

    // The page shows the last result until a check is asked for. It only
    // creates the shared signer model and loads its configuration when nothing has yet.
    Component.onCompleted: if (!root.discovery) ApplicationModels.walletController.creation.ensureSigners()
}
