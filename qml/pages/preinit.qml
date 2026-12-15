// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Controls 2.15
import org.bitcoincore.qt 1.0
import "../controls"
import "./onboarding"

ApplicationWindow {
    id: appWindow
    objectName: "preInitWindow"
    title: qsTr("Bitcoin Core App")
    minimumWidth: 800
    minimumHeight: 665
    // Without a size, the window starts 1 x 1 on some platforms, and the main
    // window takes over this window's geometry.
    width: minimumWidth
    height: minimumHeight
    color: Theme.color.background
    LayoutMirroring.enabled: LocaleFormat.rightToLeft
    LayoutMirroring.childrenInherit: true
    palette.highlight: Theme.color.selection
    palette.highlightedText: Theme.color.selectedText
    visible: true

    readonly property bool completed: ApplicationModels.onboardingOptionsModel.setupCommitted
    readonly property bool starting: ApplicationModels.onboardingOptionsModel.setupCommitPending || completed
    signal finished()
    signal startupErrorAcknowledged()

    // Startup errors while this window is open show here instead of in a
    // second window.
    function showStartupError(text) {
        startupErrorAlert.message = text
        startupErrorAlert.open()
    }

    AppPreferences { id: preferences }

    AlertPopup {
        objectName: "preInitPreferencesError"
        shown: !appWindow.starting && preferences.error.length > 0
        dismissible: false
        tone: AlertPopup.Error
        title: qsTr("Unable to load preferences")
        message: preferences.error
        AlertAction {
            text: qsTr("Retry preferences")
            buttonObjectName: "preInitPreferencesRetry"
            closesPopup: false
            enabled: !preferences.pending
            onTriggered: preferences.retry()
        }
    }

    OnboardingWizard {
        objectName: "preInitSetupWizard"
        anchors.fill: parent
        // Keep the wizard's footer above recovery buttons and errors shown at the bottom.
        anchors.bottomMargin: {
            let bottomSpace = 0
            if (previewErrorText.visible) bottomSpace = Math.max(bottomSpace, previewErrorText.height + 40)
            if (commitErrorText.visible) bottomSpace = Math.max(bottomSpace, commitErrorText.height + 20)
            if (recoveryButtonsRow.visible) bottomSpace = Math.max(bottomSpace, recoveryButtonsRow.height + recoveryButtonsRow.anchors.bottomMargin + Theme.space.m)
            return bottomSpace
        }
        preInit: true
        settingsModel: ApplicationModels.onboardingOptionsModel
        assumedBlockchainSize: ApplicationModels.onboardingOptionsModel.assumedBlockchainSize
        assumedChainstateSize: ApplicationModels.onboardingOptionsModel.assumedChainstateSize
        enabled: !ApplicationModels.onboardingOptionsModel.setupCommitPending && !ApplicationModels.onboardingOptionsModel.setupCommitted && !ApplicationModels.onboardingOptionsModel.setupPartial && !ApplicationModels.onboardingOptionsModel.setupUncertain
        onFinished: ApplicationModels.onboardingOptionsModel.commitSettings()
    }

    Connections {
        target: ApplicationModels.onboardingOptionsModel
        function onSettingsCommitted() {
            appWindow.finished()
        }
    }
    Row {
        id: recoveryButtonsRow
        readonly property bool showRetryChecks: ApplicationModels.onboardingOptionsModel.setupCommitError.length > 0 && !ApplicationModels.onboardingOptionsModel.setupPartial && !ApplicationModels.onboardingOptionsModel.setupUncertain
        readonly property bool showQueryOutcome: ApplicationModels.onboardingOptionsModel.setupUncertain
        readonly property bool showCompleteSaved: ApplicationModels.onboardingOptionsModel.setupPartial && !ApplicationModels.onboardingOptionsModel.setupUncertain
        visible: showRetryChecks || showQueryOutcome || showCompleteSaved
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 65
        spacing: Theme.space.m
        NeutralButton {
            id: retrySetupChecksButton
            objectName: "preInitRetrySetupChecks"
            buttonSize: NeutralButton.Large
            text: qsTr("Retry checks")
            visible: recoveryButtonsRow.showRetryChecks
            enabled: !ApplicationModels.onboardingOptionsModel.setupCommitPending
            onClicked: ApplicationModels.onboardingOptionsModel.retrySetupChecks()
        }
        NeutralButton {
            id: querySetupOutcomeButton
            objectName: "preInitQuerySetupOutcome"
            buttonSize: NeutralButton.Large
            text: qsTr("Check setup")
            visible: recoveryButtonsRow.showQueryOutcome
            enabled: !ApplicationModels.onboardingOptionsModel.setupCommitPending
            onClicked: ApplicationModels.onboardingOptionsModel.querySetupOutcome()
        }
        PrimaryButton {
            id: completeSavedSetupButton
            objectName: "preInitCompleteSavedSetup"
            text: qsTr("Complete saved setup")
            visible: recoveryButtonsRow.showCompleteSaved
            enabled: !ApplicationModels.onboardingOptionsModel.setupCommitPending
            onClicked: ApplicationModels.onboardingOptionsModel.completeSavedSetup()
        }
    }
    CoreText {
        id: commitErrorText
        objectName: "preInitSettingsCommitError"
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        width: parent.width - 40
        visible: !appWindow.starting && text.length > 0
        text: ApplicationModels.onboardingOptionsModel.setupCommitError
        color: Theme.color.dangerText
        horizontalAlignment: Text.AlignHCenter
        textStyle: Theme.text.description
        wrap: true
    }
    CoreText {
        id: previewErrorText
        objectName: "preInitPreviewErrorText"
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.margins: 20
        visible: !appWindow.starting && ApplicationModels.onboardingOptionsModel.previewError.length > 0
        text: ApplicationModels.onboardingOptionsModel.previewError
        color: Theme.color.dangerText
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.WordWrap
        textStyle: Theme.text.description
    }

    Item {
        objectName: "preInitStartupOverlay"
        anchors.fill: parent
        visible: appWindow.starting
        z: 100

        Rectangle {
            anchors.fill: parent
            color: Theme.color.background
        }

        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.AllButtons
            hoverEnabled: true
        }

        SpinningIndicator {
            objectName: "preInitStartupBusyIndicator"
            anchors.centerIn: parent
            width: 32
            height: 32
            strokeWidth: 3
            running: appWindow.starting
        }

        focus: visible
        onVisibleChanged: {
            if (visible) {
                forceActiveFocus()
            }
        }
        Keys.onPressed: (event) => {
            event.accepted = true
        }
    }

    AlertPopup {
        id: startupErrorAlert
        objectName: "preInitStartupErrorPopup"
        title: qsTr("There was an issue starting up.")
        messageObjectName: "preInitStartupErrorMessage"
        messageTextFormat: Text.PlainText

        AlertAction {
            text: qsTr("Close")
            buttonObjectName: "preInitStartupErrorCloseButton"
        }

        onClosed: appWindow.startupErrorAcknowledged()
    }
}
