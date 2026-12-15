// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Layouts 1.15

import "../controls"

// Chooses a full backup or a watch-only copy, then where to save it (#1057).
DialogPopup {
    id: root
    objectName: "backupWalletPopup"

    property string walletName: ""
    property bool watchOnly: false
    property bool encrypted: false

    signal locationRequested()

    title: root.walletName.length > 0
        //: %1 is the name of the wallet being backed up or exported.
        ? qsTr("Back up or export %1").arg(root.walletName)
        : qsTr("Back up or export wallet")
    implicitWidth: 520

    contentItem: ColumnLayout {
        spacing: Theme.space.xl

        DialogHeader {
            Layout.fillWidth: true
            title: root.title
            closeButtonObjectName: "backupWalletClose"
            onCloseRequested: root.close()
        }

        ColumnLayout {
            Layout.fillWidth: true
            spacing: Theme.space.m

            OptionButton {
                objectName: "backupTypeFull"
                Layout.fillWidth: true
                selected: !root.watchOnly
                surfaceSelectionStyle: true
                baseSurfaceColor: Theme.color.surface2
                text: qsTr("Full backup")
                description: qsTr("Includes private keys. Restores a wallet that can spend.")
                onClicked: root.watchOnly = false
            }

            OptionButton {
                objectName: "backupTypeWatchOnly"
                Layout.fillWidth: true
                selected: root.watchOnly
                surfaceSelectionStyle: true
                baseSurfaceColor: Theme.color.surface2
                text: qsTr("Watch-only copy")
                //: Describes a watch-only wallet file for restoring on another Bitcoin Core node.
                description: qsTr("No private keys. Shows balance and history, but cannot spend.")
                onClicked: root.watchOnly = true
            }
        }

        CoreText {
            objectName: "backupWalletWarning"
            Layout.fillWidth: true
            text: root.watchOnly
                ? qsTr("This file cannot recover funds. Anyone with this file can see your balance, transaction history, address labels, and payment memos.")
                : root.encrypted
                ? qsTr("Anyone with this file and your password can spend your bitcoin. Keep it somewhere safe.")
                : qsTr("Anyone with this file can spend your bitcoin. Keep it somewhere safe.")
            textStyle: Theme.text.description
            color: Theme.color.neutral8
            horizontalAlignment: Text.AlignLeft
        }

        PrimaryButton {
            objectName: "backupChooseLocation"
            Layout.fillWidth: true
            text: root.watchOnly ? qsTr("Save watch-only copy…") : qsTr("Save backup…")
            onClicked: root.locationRequested()
        }

        CoreText {
            Layout.fillWidth: true
            text: qsTr("Restore either file with Import wallet.")
            textStyle: Theme.text.caption
            color: Theme.color.neutral7
            horizontalAlignment: Text.AlignHCenter
        }
    }
}
