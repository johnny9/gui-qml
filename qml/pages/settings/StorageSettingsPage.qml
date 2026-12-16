// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Controls 2.15
import QtQuick.Layouts 1.15
import org.bitcoincore.qt 1.0

import "../../controls"
import "../../components"

SettingsPage {
    id: root
    objectName: "storageSettingsPage"
    title: qsTr("Storage")
    showBackButton: false

    required property var settingsModel
    property bool onboarding: false
    readonly property var pruneStatus: (settingsModel.coreSettingStatuses || ({})).prune || ({})
    readonly property bool pruneCanEdit: pruneStatus.canEdit !== false
    readonly property string pruneInfoText: pruneStatus.infoText || ""
    readonly property string pruneTargetError: settingsModel.pruneTargetError || ""
    readonly property string storageError: !root.onboarding && settingsModel.storageError ? settingsModel.storageError : ""
    property string draftPruneText: settingsModel.pruneTargetText

    Connections {
        target: root.settingsModel
        function onPruneTargetInputChanged() {
            root.draftPruneText = root.settingsModel.pruneTargetText
            pruneTargetRow.syncFromText()
        }
    }

    FormSection {
        Layout.fillWidth: true
        title: qsTr("Block storage")
        surfaceLevel: root.onboarding ? 1 : 0

        SwitchRow {
            objectName: "pruneSettingRow"
            Layout.fillWidth: true
            title: qsTr("Store recent blocks only")
            titleWrap: true
            dividerColor: Theme.color.surfaceDivider
            supportingText: root.pruneInfoText
            enabled: root.pruneCanEdit
            switchObjectName: "pruneSwitch"
            checked: root.settingsModel.prune
            onToggled: root.settingsModel.prune = checked
        }

        TextFieldRow {
            id: pruneTargetRow
            Layout.fillWidth: true
            title: qsTr("Block storage target (MiB)")
            description: qsTr("Minimum 550 MiB, or 1 for manual pruning.")
            titleWrap: true
            stacksTrailingItem: root.width < 460 || Theme.textScale > 1.25
            enabled: root.settingsModel.prune && root.pruneCanEdit
            fieldObjectName: "pruneTargetInput"
            fieldWidth: 100
            fieldBackgroundColor: Theme.color.surface(root.onboarding ? 3 : 2)
            text: root.onboarding ? root.settingsModel.pruneTargetText : root.draftPruneText
            errorText: root.pruneTargetError
            showDivider: false
            onTextEdited: function(text) {
                if (root.onboarding) root.settingsModel.editPruneTarget(text)
                else root.draftPruneText = text
            }
            onEditingFinished: {
                if (root.onboarding) return
                if (ApplicationModels.nodeModel && ApplicationModels.nodeModel.shutdownRequested) return
                root.settingsModel.editPruneTarget(pruneTargetRow.field.text)
            }
        }
    }

    CoreText {
        objectName: "storageSettingsError"
        Layout.fillWidth: true
        visible: root.storageError.length > 0 && root.storageError !== root.pruneTargetError
        text: root.storageError
        color: Theme.color.dangerText
        textStyle: Theme.text.caption
        horizontalAlignment: Text.AlignLeft
        wrap: true
    }

    NeutralButton {
        objectName: "restoreValidPruneInput"
        visible: root.pruneTargetError.length > 0
        Layout.minimumWidth: 0
        Layout.maximumWidth: root.contentLayout.width
        wrapText: true
        text: qsTr("Restore the last valid target")
        onClicked: root.settingsModel.discardPruneInput()
    }

    NeutralButton {
        objectName: "onboardingConfirmUnpruning"
        visible: root.onboarding
            && root.settingsModel.existingProfile === true
            && root.settingsModel.currentStorageChoice > 0
            && !root.settingsModel.prune
        enabled: root.settingsModel.unpruningConfirmed !== true
        Layout.fillWidth: true
        Layout.minimumWidth: 0
        wrapText: true
        text: root.settingsModel.unpruningConfirmed === true
            ? qsTr("Full blockchain redownload allowed")
            : qsTr("Allow rebuilding and downloading blocks if this profile was pruned")
        onClicked: root.settingsModel.confirmUnpruning()
    }

    FormSection {
        Layout.fillWidth: true
        title: qsTr("Data directory")
        surfaceLevel: root.onboarding ? 1 : 0
        description: root.onboarding
            ? qsTr("Where Bitcoin Core stores blockchain and wallet data.")
            : qsTr("Selected before startup. The data directory cannot be changed while the node is running.")

        FormRow {
            Layout.fillWidth: true
            title: qsTr("Location")
            showDivider: false
            bodyItem: CoreText {
                objectName: "dataDirectoryValue"
                Layout.fillWidth: true
                text: root.settingsModel.dataDir
                color: Theme.color.neutral7
                textStyle: Theme.text.monoCaption
                horizontalAlignment: Text.AlignLeft
                wrapMode: Text.WrapAtWordBoundaryOrAnywhere
            }
        }
    }

    ToastBanner {
        objectName: "storageRestartNotice"
        shown: !root.onboarding && root.settingsModel.storageSettingsDirty
        Layout.fillWidth: true
        Layout.maximumWidth: root.contentLayout.width
        text: qsTr("Restart the application for these changes to take effect.")
    }

    AlertPopup {
        id: unpruneConfirmationPopup
        objectName: "unpruneConfirmationPopup"
        parent: Overlay.overlay
        shown: !root.onboarding && root.settingsModel.unpruneConfirmationRequired === true
        onCloseRequested: root.settingsModel.cancelUnprune()
        title: qsTr("Disable block pruning?")
        message: qsTr("Returning to full storage after pruning may require rebuilding and downloading the blockchain again.")
        escapeAction: cancelUnpruneAction

        AlertAction {
            id: cancelUnpruneAction
            text: qsTr("Cancel")
            role: AlertAction.Cancel
            buttonObjectName: "unpruneConfirmationCancel"
            closesPopup: false
            onTriggered: root.settingsModel.cancelUnprune()
        }

        AlertAction {
            text: qsTr("Disable pruning")
            role: AlertAction.Normal
            buttonObjectName: "unpruneConfirmationConfirm"
            closesPopup: false
            onTriggered: root.settingsModel.confirmUnprune()
        }
    }
}
