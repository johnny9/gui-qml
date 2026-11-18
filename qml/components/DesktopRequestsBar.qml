// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
import QtQuick 2.15
import QtQuick.Controls 2.15
import QtQuick.Layouts 1.15
import org.bitcoincore.qt 1.0
import "../controls"

Pane {
    id: root
    objectName: "desktopRequestsBar"
    property DesktopIntentModel mailbox: null
    property bool continuationAvailable: false
    signal continueRequested()
    visible: mailbox !== null && (mailbox.pendingCount > 0 || mailbox.hasInspection || mailbox.error.length > 0)
    padding: Theme.space.l
    background: Rectangle {
        color: Theme.color.surface1
        Separator {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            color: Theme.color.surfaceDivider
        }
    }
    contentItem: ColumnLayout {
        spacing: Theme.space.m
        CoreText {
            Layout.fillWidth: true
            textFormat: Text.PlainText
            textStyle: Theme.text.description
            horizontalAlignment: Text.AlignLeft
            text: root.mailbox && root.mailbox.hasInspection
                ? root.mailbox.inspectionText
                : qsTr("Desktop requests waiting: %1").arg(root.mailbox ? root.mailbox.pendingCount : 0)
            wrapMode: Text.WordWrap
        }
        CoreText {
            Layout.fillWidth: true
            textFormat: Text.PlainText
            textStyle: Theme.text.caption
            color: Theme.color.dangerText
            horizontalAlignment: Text.AlignLeft
            visible: text.length > 0
            text: root.mailbox ? root.mailbox.error : ""
            wrapMode: Text.WordWrap
        }
        RowLayout {
            spacing: Theme.space.s
            NeutralButton {
                objectName: "desktopRequestInspect"
                text: qsTr("Inspect")
                visible: root.mailbox !== null && !root.mailbox.hasInspection
                enabled: root.mailbox !== null && root.mailbox.canInspect
                onClicked: root.mailbox.inspectNext()
            }
            PrimaryButton {
                objectName: "desktopRequestContinue"
                text: qsTr("Use in selected wallet")
                visible: root.mailbox !== null && root.mailbox.hasInspection
                enabled: root.continuationAvailable && root.mailbox !== null && root.mailbox.canContinue
                onClicked: root.continueRequested()
            }
            NeutralButton {
                objectName: "desktopRequestCloseInspection"
                buttonSize: NeutralButton.Large
                text: qsTr("Close inspection")
                visible: root.mailbox !== null && root.mailbox.hasInspection
                onClicked: root.mailbox.closeInspection()
            }
            NeutralButton {
                objectName: "desktopRequestDismiss"
                buttonSize: root.mailbox !== null && root.mailbox.hasInspection ? NeutralButton.Large : NeutralButton.Medium
                text: root.mailbox && root.mailbox.pendingCount > 0 ? qsTr("Dismiss queued request") : qsTr("Dismiss message")
                enabled: root.mailbox !== null && root.mailbox.canDismiss
                onClicked: root.mailbox.dismiss()
            }
            NeutralButton {
                objectName: "desktopRequestReconcile"
                buttonSize: root.mailbox !== null && root.mailbox.hasInspection ? NeutralButton.Large : NeutralButton.Medium
                text: qsTr("Check status")
                visible: root.mailbox !== null && root.mailbox.canReconcile
                onClicked: root.mailbox.reconcile()
            }
        }
    }
}
