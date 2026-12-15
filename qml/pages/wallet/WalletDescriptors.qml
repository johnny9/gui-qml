// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Layouts 1.15
import org.bitcoincore.qt 1.0

import "../../controls"
import "../../components"

// The wallet's public descriptors, one row per address type (#1057).
SettingsPage {
    id: root
    objectName: "walletDescriptorsPage"

    property WalletModel wallet: null
    property var clipboard: Clipboard
    readonly property WalletBackupInterface backups: descriptors.backups
    readonly property var exports: root.backups ? root.backups.descriptorExports : []
    // Descriptors that no longer give out addresses but may still hold funds.
    readonly property var inactiveExports: root.backups ? root.backups.inactiveDescriptorExports : []
    readonly property var completeExports: root.exports.concat(root.inactiveExports)
    readonly property bool coversChange: root.completeExports.length > 0 && root.completeExports.every(item => item.coversChange)
    readonly property string sharedFingerprint: {
        const fingerprints = new Set(root.completeExports.map(item => item.fingerprint))
        return fingerprints.size === 1 ? root.completeExports[0].fingerprint : ""
    }

    signal descriptorRequested(string addressType)

    title: qsTr("Descriptors")
    backButtonObjectName: "walletDescriptorsBackButton"
    maximumContentWidth: 706
    contentSpacing: Theme.space.l

    function shortKey(key) {
        return key.length > 17 ? key.substring(0, 8) + "..." + key.substring(key.length - 8) : key
    }

    // "sh(wpkh)" and a key become "sh(wpkh(tpubDDen...WQTz))".
    function shortDescriptor(item) {
        const scripts = item.scriptName.replace(/\)/g, "").split("(")
        return scripts.join("(") + "(" + shortKey(item.xpub) + ")".repeat(scripts.length)
    }

    // Reads the descriptors again while this page shows them.
    WalletBackupController {
        id: descriptors
        active: root.visible
        backups: root.wallet ? root.wallet.backups : null
    }

    DescriptorPrivacyNote {
        objectName: "descriptorsListNote"
        Layout.fillWidth: true
    }

    FormSection {
        objectName: "descriptorsTypeList"
        visible: root.completeExports.length > 0
        Layout.fillWidth: true
        title: qsTr("Address types")
        // Imported descriptors can cover receive addresses only.
        footerText: {
            if (root.sharedFingerprint === "") {
                return root.coversChange ? qsTr("Each descriptor covers receive and change addresses.") : ""
            }
            return root.coversChange
                //: %1 is the wallet's BIP32 master key fingerprint.
                ? qsTr("Fingerprint %1. Each descriptor covers receive and change addresses.").arg(root.sharedFingerprint)
                //: %1 is the wallet's BIP32 master key fingerprint.
                : qsTr("Fingerprint %1.").arg(root.sharedFingerprint)
        }

        // Keep repeated rows in a Column positioner, not FormSection's ColumnLayout:
        // a Repeater inside a Quick Layout crashes on Qt 6.4 (QTBUG-111792).
        Column {
            id: descriptorRowsColumn
            Layout.fillWidth: true
            Layout.preferredWidth: parent ? parent.width : 0
            spacing: 0

            Repeater {
                model: root.completeExports

                ListRow {
                    id: typeRow
                    required property var modelData
                    required property int index
                    readonly property bool inactive: typeRow.index >= root.exports.length
                    readonly property string rowId: typeRow.inactive ? "inactive" + (typeRow.index - root.exports.length) : typeRow.modelData.id
                    objectName: "descriptorsType_" + typeRow.rowId
                    width: descriptorRowsColumn.width
                    interactive: !typeRow.inactive
                    title: typeRow.modelData.label
                    description: typeRow.inactive
                        //: Shown under an address type in the descriptors list for keys that no longer give out new addresses, such as keys from before a password was set. %1 is a shortened descriptor.
                        ? qsTr("Previous key %1").arg(root.shortDescriptor(typeRow.modelData))
                        : root.shortDescriptor(typeRow.modelData)
                    showDivider: typeRow.index < root.completeExports.length - 1
                    showsDisclosureIndicator: !typeRow.inactive
                    onClicked: if (!typeRow.inactive) root.descriptorRequested(typeRow.modelData.id)
                    trailingItem: CopyButton {
                        objectName: "descriptorsTypeCopy_" + typeRow.rowId
                        displayMode: CopyButton.IconOnly
                        Accessible.name: qsTr("Copy %1 descriptor").arg(typeRow.modelData.label)
                        onCopyRequested: root.clipboard.setText(typeRow.modelData.descriptor)
                    }
                }
            }
        }
    }

    DescriptorCopyAll {
        visible: root.completeExports.length > 0 || (root.backups !== null && root.backups.descriptorImportJson.length > 0)
        Layout.fillWidth: true
        backups: root.backups
        clipboard: root.clipboard
    }
}
