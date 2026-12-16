// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Layouts 1.15
import org.bitcoincore.qt 1.0

import "../../controls"
import "../../components"

SettingsPage {
    id: root
    objectName: "walletDescriptorDetailPage"

    property WalletModel wallet: null
    property string addressType: ""
    property var clipboard: Clipboard
    property bool extendedKeyFormat: false
    // Opened without the Descriptors list, so it also offers what the list does.
    property bool standalone: false
    readonly property WalletBackupInterface backups: descriptors.backups
    readonly property var exportItem: root.backups
        ? root.backups.descriptorExports.find(item => item.id === root.addressType) || null : null
    // Previous keys of this type are separate descriptors.
    readonly property bool hasPreviousKeys: !!root.backups
        && root.backups.inactiveDescriptorExports.some(item => item.id === root.addressType)
    readonly property bool extendedKeyAvailable: !!root.exportItem && root.exportItem.extendedKey !== ""
    readonly property bool showsExtendedKey: root.extendedKeyFormat && root.extendedKeyAvailable
    readonly property string payload: !root.exportItem ? ""
        : root.showsExtendedKey ? root.exportItem.extendedKey : root.exportItem.descriptor

    title: root.exportItem ? root.exportItem.label : qsTr("Descriptor")
    backButtonObjectName: "walletDescriptorDetailBackButton"
    maximumContentWidth: 560
    contentSpacing: Theme.space.l

    // Reads the descriptors again while this page shows them.
    WalletBackupController {
        id: descriptors
        active: root.visible
        backups: root.wallet ? root.wallet.backups : null
    }

    Timer {
        id: copiedTimer
        interval: 1000
    }

    DescriptorPrivacyNote {
        objectName: "descriptorsPrivacyNote"
        visible: root.standalone
        Layout.fillWidth: true
    }

    SegmentedPicker {
        objectName: "descriptorsFormatPicker"
        Layout.fillWidth: true
        //: Export formats: an output descriptor, or a bare xpub/ypub/zpub key for wallets that only accept those.
        model: [qsTr("Descriptor"), {text: qsTr("Extended key"), enabled: root.extendedKeyAvailable}]
        currentIndex: root.showsExtendedKey ? 1 : 0
        onSelected: index => root.extendedKeyFormat = index === 1
    }

    // A bare key has no script type, so an importer can guess another one.
    // SegWit keys carry theirs in the ypub or zpub prefix.
    ToastBanner {
        readonly property string shownType: root.exportItem ? root.exportItem.id : ""
        objectName: "descriptorsScriptTypeWarning"
        Layout.fillWidth: true
        shown: root.showsExtendedKey && (shownType === "bech32m" || shownType === "legacy")
        tone: ToastBanner.Warning
        textObjectName: "descriptorsScriptTypeWarningText"
        text: shownType === "legacy"
            //: "Bitcoin Core App" is this app's name.
            ? qsTr("This key doesn't record that it is for Legacy addresses. A wallet that imports it as another address type will give out addresses this wallet doesn't watch, and payments to them won't show here. Bitcoin Core App, like many wallets, imports a bare key as SegWit. Use the descriptor unless the other wallet asks for a Legacy key.")
            //: "Bitcoin Core App" is this app's name.
            : qsTr("This key doesn't record that it is for Taproot. A wallet that imports it as another address type will give out addresses this wallet doesn't watch, and payments to them won't show here. Bitcoin Core App, like many wallets, imports a bare key as SegWit. Use the descriptor unless the other wallet asks for a Taproot key.")
    }

    Rectangle {
        readonly property real side: Math.min(parent.width, 240)
        Layout.preferredWidth: side
        Layout.preferredHeight: side
        Layout.alignment: Qt.AlignHCenter
        radius: Theme.radius.cardInset
        color: Theme.color.qrBackground

        QRImage {
            objectName: "descriptorsQRImage"
            anchors.fill: parent
            anchors.margins: Theme.space.l
            code: root.payload
            backgroundColor: Theme.color.qrBackground
            foregroundColor: Theme.color.qrForeground
        }
    }

    AddressLabel {
        objectName: "descriptorsKeyText"
        visible: root.showsExtendedKey
        Layout.fillWidth: true
        address: visible && root.exportItem ? root.exportItem.extendedKey : ""
        textStyle: Theme.text.monoDescription
        clipboard: root.clipboard
        surfaceLevel: 0
    }

    DescriptorText {
        objectName: "descriptorsDetail"
        visible: !root.showsExtendedKey && !!root.exportItem
        Layout.fillWidth: true
        parts: visible ? root.exportItem.descriptorParts : ({})
        descriptor: visible ? root.exportItem.descriptor : ""
        clipboard: root.clipboard
    }

    FormSection {
        Layout.fillWidth: true

        ValueRow {
            id: fingerprintRow
            objectName: "descriptorsFingerprint"
            visible: !!root.exportItem && root.exportItem.fingerprint !== ""
            Layout.fillWidth: true
            //: BIP32 fingerprint of the wallet's master key.
            title: qsTr("Master fingerprint")
            value: root.exportItem ? root.exportItem.fingerprint : ""
            valueTextStyle: Theme.text.monoDescription
            showDivider: derivationPathRow.visible || chainsRow.visible
        }

        ValueRow {
            id: derivationPathRow
            objectName: "descriptorsDerivationPath"
            visible: !!root.exportItem && root.exportItem.derivationPath !== ""
            Layout.fillWidth: true
            title: qsTr("Derivation path")
            value: root.exportItem ? root.exportItem.derivationPath : ""
            valueTextStyle: Theme.text.monoDescription
            showDivider: chainsRow.visible
        }

        ValueRow {
            id: chainsRow
            objectName: "descriptorsChains"
            visible: !root.showsExtendedKey && !!root.exportItem
            Layout.fillWidth: true
            //: Derivation branches the descriptor covers: receiving addresses and change addresses.
            title: qsTr("Chains")
            value: !root.exportItem ? ""
                : root.exportItem.changeChain === "" ? qsTr("Receive %1").arg(root.exportItem.receiveChain)
                : qsTr("Receive %1, change %2").arg(root.exportItem.receiveChain).arg(root.exportItem.changeChain)
            showDivider: false
        }
    }

    CoreText {
        objectName: "descriptorsNote"
        Layout.fillWidth: true
        text: {
            if (!root.exportItem) return ""
            //: "Back up or export wallet" is the wallet settings action that saves a watch-only copy of the whole wallet.
            let note = qsTr("Only includes funds on %1 addresses. For a copy of the whole wallet, use Back up or export wallet.").arg(root.exportItem.label)
            if (root.hasPreviousKeys) {
                //: %1 is an address type. "Copy all for Bitcoin Core" is a button on the Descriptors page.
                note += " " + qsTr("Funds on previous %1 keys are not included. To include them, use Copy all for Bitcoin Core on Descriptors, or save a watch-only copy.").arg(root.exportItem.label)
            }
            return note
        }
        textStyle: Theme.text.caption
        color: Theme.color.neutral7
        horizontalAlignment: Text.AlignLeft
    }

    NeutralButton {
        objectName: "descriptorsCopyButton"
        buttonSize: NeutralButton.Large
        Layout.fillWidth: true
        enabled: root.payload !== ""
        text: copiedTimer.running ? qsTr("Copied")
            : root.showsExtendedKey ? qsTr("Copy extended key")
            : qsTr("Copy descriptor")
        onClicked: {
            root.clipboard.setText(root.payload)
            copiedTimer.restart()
        }
    }

    DescriptorCopyAll {
        visible: root.standalone && !!root.exportItem
        Layout.fillWidth: true
        backups: root.backups
        clipboard: root.clipboard
    }
}
