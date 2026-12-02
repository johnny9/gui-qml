// Copyright (c) 2023 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Controls 2.15
import QtQuick.Layouts 1.15
import org.bitcoincore.qt 1.0
import "../../controls"

Page {
    id: root
    objectName: "shutdownPage"
    readonly property int lifecyclePhase: ApplicationModels.nodeModel.lifecyclePhase
    readonly property string busyReason: ApplicationModels.nodeModel.shutdownBusyReason
    readonly property bool canQuitAnyway: ApplicationModels.nodeModel.canQuitAnyway
    background: null

    ColumnLayout {
        anchors.centerIn: parent
        width: parent.width
        spacing: 10
        Icon {
            Layout.alignment: Qt.AlignCenter
            Layout.bottomMargin: 20
            source: "image://images/shutdown"
            color: Theme.color.neutral9
            size: 60
        }
        PageHeading {
            objectName: "shutdownHeading"
            Layout.alignment: Qt.AlignCenter
            Layout.fillWidth: true
            Layout.leftMargin: 20
            Layout.rightMargin: 20
            title: root.lifecyclePhase === NodeLifecycle.Stopped
                ? qsTr("Shutdown complete")
                : (root.busyReason.length > 0 ? qsTr("Finishing: %1").arg(root.busyReason) : qsTr("Saving…"))
            titleAlignment: Text.AlignHCenter
            description: qsTr("Do not shut down the computer until this is done.")
            descriptionTextStyle: Theme.text.body
        }
        NeutralButton {
            objectName: "quitAnywayButton"
            Layout.alignment: Qt.AlignCenter
            Layout.topMargin: 10
            visible: root.canQuitAnyway && root.lifecyclePhase !== NodeLifecycle.Stopped
            enabled: visible
            text: qsTr("Quit anyway")
            onClicked: ApplicationModels.nodeModel.quitAnyway()
        }
    }
}
