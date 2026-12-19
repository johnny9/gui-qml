// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Controls 2.15
import QtQuick.Layouts 1.15
import org.bitcoincore.qt 1.0

import "../controls"

// Every field of one transaction input, output or recipient. The caller
// requests the entry and opens the popup; the document only loads while open.
DialogPopup {
    id: root

    property bool loading: false
    property string errorText: ""
    property var document: null
    property string documentObjectName: "transactionEntryDocument"
    // Off by default so send review stays unmasked while activity details mask amounts.
    property bool hidesAmounts: false
    readonly property bool amountsHidden: hidesAmounts && ApplicationModels.optionsModel !== null
        && ApplicationModels.optionsModel.hideAmounts === true
    readonly property string maskText: "∗∗∗∗∗∗∗∗∗∗"

    function isAmountField(fieldName) {
        const name = String(fieldName || "")
        const leaf = name.slice(name.lastIndexOf(".") + 1)
        return leaf === "amount" || leaf === "amountSat" || leaf === "amountDisplay"
            || leaf === "amountSats" || leaf === "fee" || leaf === "feeSat"
            || leaf === "feeAmount" || leaf === "feeRateSatPerVb"
            || leaf === "netAmountSat" || leaf === "walletDebitSat"
            || leaf === "walletCreditSat" || leaf === "totalInputSat"
            || leaf === "totalOutputSat"
    }

    function displayedContent(entry) {
        const content = entry && entry.content !== undefined ? String(entry.content) : ""
        if (!root.amountsHidden || content.length === 0) return content
        const name = entry && entry.field !== undefined ? String(entry.field) : ""
        if (root.isAmountField(name)) return root.maskText
        const leaf = name.slice(name.lastIndexOf(".") + 1)
        if (leaf === "uri") {
            return content.replace(/([?&]amount=)[^&#]*/gi, "$1" + root.maskText)
        }
        return content
    }

    title: qsTr("Complete entry")
    implicitWidth: 720
    implicitHeight: 600

    contentItem: ColumnLayout {
        spacing: Theme.space.ml

        DialogHeader {
            Layout.fillWidth: true
            title: root.title
            onCloseRequested: root.close()
        }

        SpinningIndicator {
            Layout.alignment: Qt.AlignHCenter
            visible: root.loading
            running: visible
        }

        CoreText {
            Layout.fillWidth: true
            visible: text.length > 0
            text: root.errorText
            textStyle: Theme.text.description
            color: Theme.color.dangerText
            wrapMode: Text.WordWrap
            horizontalAlignment: Text.AlignLeft
        }

        ListView {
            id: fields
            objectName: root.documentObjectName
            Layout.fillWidth: true
            Layout.fillHeight: true
            model: root.opened ? root.document : null
            cacheBuffer: 0
            reuseItems: true
            clip: true
            spacing: Theme.space.ml
            ScrollBar.vertical: ScrollBar {}

            delegate: ColumnLayout {
                id: field
                required property var entry
                width: fields.width
                spacing: Theme.space.xs

                CoreText {
                    Layout.fillWidth: true
                    text: field.entry.field
                    textStyle: Theme.text.captionStrong
                    wrapMode: Text.WordWrap
                    horizontalAlignment: Text.AlignLeft
                }

                SelectableText {
                    objectName: "transactionEntryFieldValue_" + field.entry.field
                    Layout.fillWidth: true
                    text: root.displayedContent(field.entry)
                    textStyle: Theme.text.monoCaption
                    wrapMode: TextEdit.WrapAnywhere
                    Accessible.name: root.amountsHidden && root.isAmountField(field.entry.field)
                        ? qsTr("Hidden amount") : text
                }
            }
        }
    }
}
