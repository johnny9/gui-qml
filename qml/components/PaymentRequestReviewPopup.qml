// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Controls 2.15
import QtQuick.Layouts 1.15
import org.bitcoincore.qt 1.0

import "../controls"

// Shows an incoming payment request before it fills in the Send form (#934).
DialogPopup {
    id: root
    objectName: "paymentRequestReviewPopup"

    //! The inspected request, or null.
    property PaymentImportOperation request: null
    //! A wallet is selected that can take the request.
    property bool canApply: false

    signal applyRequested()
    signal discardRequested()

    readonly property real valueWidth: root.availableWidth * 0.65

    //: Title of the dialog that shows an incoming payment request before it fills in the Send form.
    title: qsTr("Review payment request")
    implicitWidth: 520
    // A stray click outside must not discard the request.
    closesOnPressOutside: false

    BitcoinAmount {
        id: reviewAmount
        satoshi: root.request !== null && root.request.hasAmount ? root.request.amount : 0
        unit: ApplicationModels.optionsModel.displayUnit
    }

    contentItem: ColumnLayout {
        spacing: 0

        DialogHeader {
            Layout.fillWidth: true
            Layout.bottomMargin: Theme.space.xxl
            title: root.title
            closeButtonObjectName: "paymentRequestReviewCloseButton"
            onCloseRequested: root.discardRequested()
        }

        // A long message scrolls here, so the actions stay in reach.
        ScrollView {
            id: detailsScroll
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.preferredHeight: detailsSection.implicitHeight
            contentWidth: availableWidth
            clip: true
            ScrollBar.horizontal.policy: ScrollBar.AlwaysOff

            FormSection {
                id: detailsSection
                objectName: "paymentRequestReviewSection"
                width: detailsScroll.availableWidth
                backgroundColor: Theme.color.surface2

                FormRow {
                    Layout.fillWidth: true
                    //: Row label in the payment request review. The value is the bitcoin address the payment goes to.
                    title: qsTr("Address")
                    trailingItem: AddressLabel {
                        objectName: "paymentRequestReviewAddress"
                        Layout.preferredWidth: root.valueWidth
                        address: root.request !== null ? root.request.address : ""
                        surfaceLevel: 2
                        textStyle: Theme.text.monoCaption
                        textAlignment: Text.AlignRight
                        leftPadding: 0
                        rightPadding: 0
                    }
                }

                ValueRow {
                    id: amountRow
                    Layout.fillWidth: true
                    //: Row label in the payment request review. The value is the amount the request asks for.
                    title: qsTr("Amount")
                    value: root.request !== null && root.request.hasAmount ? reviewAmount.displayWithUnit
                        //: Amount in the payment request review when the request has none; the Send form keeps its amount.
                        : qsTr("Not specified, keeps the amount in the form")
                    valueTextStyle: root.request !== null && root.request.hasAmount ? Theme.text.amountDescription : Theme.text.description
                    valueObjectName: "paymentRequestReviewAmount"
                    valueMaximumWidth: root.valueWidth
                    valueWrap: true
                    showDivider: labelRow.visible || messageRow.visible
                }

                ValueRow {
                    id: labelRow
                    Layout.fillWidth: true
                    visible: root.request !== null && root.request.publicLabel.length > 0
                    //: Row label in the payment request review. The value is the label the request suggests for the recipient.
                    title: qsTr("Label")
                    value: root.request !== null ? root.request.publicLabel : ""
                    valueObjectName: "paymentRequestReviewLabel"
                    valueMaximumWidth: root.valueWidth
                    valueWrap: true
                    showDivider: messageRow.visible
                }

                ValueRow {
                    id: messageRow
                    Layout.fillWidth: true
                    visible: root.request !== null && root.request.message.length > 0
                    //: Row label in the payment request review. The value is the message the request carries.
                    title: qsTr("Message")
                    value: root.request !== null ? root.request.message : ""
                    valueObjectName: "paymentRequestReviewMessage"
                    valueMaximumWidth: root.valueWidth
                    valueWrap: true
                    showDivider: false
                }
            }
        }

        CoreText {
            objectName: "paymentRequestReviewNoWallet"
            visible: !root.canApply
            Layout.fillWidth: true
            Layout.topMargin: Theme.space.l
            //: Shown in the payment request review when no wallet can take the request.
            text: qsTr("Select or add a wallet to use this payment request. It waits until then.")
            textStyle: Theme.text.caption
            color: Theme.color.neutral7
            horizontalAlignment: Text.AlignLeft
        }

        GridLayout {
            Layout.fillWidth: true
            Layout.topMargin: Theme.space.xxl
            columns: root.compact || discardButton.implicitWidth + applyButton.implicitWidth + Theme.space.m > root.availableWidth ? 1 : 2
            columnSpacing: Theme.space.m
            rowSpacing: Theme.space.m

            NeutralButton {
                id: discardButton
                objectName: "paymentRequestReviewDiscardButton"
                buttonSize: NeutralButton.Large
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                //: Button in the payment request review that closes it and leaves the Send form unchanged.
                text: qsTr("Not now")
                onClicked: root.discardRequested()
            }

            PrimaryButton {
                id: applyButton
                objectName: "paymentRequestReviewApplyButton"
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                enabled: root.canApply
                //: Button in the payment request review that fills in the Send form with the request.
                text: qsTr("Use in selected wallet")
                onClicked: root.applyRequested()
            }
        }
    }
}
