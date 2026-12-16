// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Controls 2.15
import QtQuick.Layouts 1.15

import "../../controls"
import "../../components"

SettingsPage {
    id: root
    objectName: "proxySettingsPage"
    title: qsTr("Proxy settings")
    backButtonObjectName: "proxySettingsBackButton"

    required property var settingsModel
    property bool onboardingModal: false

    readonly property var proxyStatus: (settingsModel.coreSettingStatuses || ({})).proxy || ({})
    readonly property var onionStatus: (settingsModel.coreSettingStatuses || ({})).onion || ({})
    readonly property bool proxyCanEdit: proxyStatus.canEdit !== false
    readonly property bool onionCanEdit: onionStatus.canEdit !== false
    readonly property string defaultProxy: settingsModel.defaultProxyAddress()

    property bool draftProxyEnabled: false
    property string draftProxyAddress: ""
    property bool draftTorEnabled: false
    property string draftTorAddress: ""
    property string saveError: ""

    readonly property string draftProxyValidationError: root.draftProxyEnabled
        ? root.settingsModel.validateProxyLocation(root.draftProxyAddress) : ""
    readonly property string draftTorValidationError: root.draftTorEnabled
        ? root.settingsModel.validateProxyLocation(root.draftTorAddress) : ""
    readonly property string effectiveSavedProxyAddress: root.settingsModel.proxyAddress.length > 0
        ? root.settingsModel.proxyAddress : root.defaultProxy
    readonly property string effectiveSavedTorAddress: root.settingsModel.torAddress.length > 0
        ? root.settingsModel.torAddress : root.defaultProxy
    readonly property bool proxyDraftDirty: (root.proxyCanEdit
        && (root.draftProxyEnabled !== root.settingsModel.proxyEnabled
            || root.draftProxyAddress !== root.effectiveSavedProxyAddress))
        || (root.onionCanEdit
        && (root.draftTorEnabled !== root.settingsModel.torEnabled
            || root.draftTorAddress !== root.effectiveSavedTorAddress))
    readonly property bool hasUnsavedDraft: root.proxyDraftDirty
    readonly property bool awaitingApply: root.settingsModel.proxySavePending === true
    readonly property bool canSaveProxyDraft: root.proxyDraftDirty && !root.awaitingApply
        && (!root.proxyCanEdit || root.draftProxyValidationError.length === 0)
        && (!root.onionCanEdit || root.draftTorValidationError.length === 0)

    signal closeRequested()

    Connections {
        target: root.settingsModel
        function onProxySaveFinished(success, error) {
            if (success) {
                root.saveError = ""
                root.exitAllowed()
                root.closeRequested()
            } else {
                root.saveError = error
            }
        }
    }

    function resetProxyDraft() {
        root.draftProxyEnabled = root.settingsModel.proxyEnabled
        root.draftProxyAddress = root.effectiveSavedProxyAddress
        root.draftTorEnabled = root.settingsModel.torEnabled
        root.draftTorAddress = root.effectiveSavedTorAddress
        root.saveError = ""
    }

    function updateProxyAddress(address) {
        root.draftProxyAddress = address
        root.saveError = ""
    }

    function updateTorAddress(address) {
        root.draftTorAddress = address
        root.saveError = ""
    }

    function commitProxyDraft() {
        if (!root.canSaveProxyDraft || root.awaitingApply) return false
        root.saveError = ""
        return root.settingsModel.saveProxySettings(
            root.draftProxyEnabled, root.draftProxyAddress,
            root.draftTorEnabled, root.draftTorAddress)
    }

    function save() { root.commitProxyDraft() }

    function requestExit() { root.requestBack() }

    function requestBack() {
        if (root.awaitingApply) return
        if (root.proxyDraftDirty) {
            discardProxyChangesPopup.open()
            return
        }
        root.exitAllowed()
        root.closeRequested()
    }

    onBack: root.requestBack()
    Component.onCompleted: root.resetProxyDraft()

    CoreText {
        objectName: "proxySettingsError"
        Layout.fillWidth: true
        text: root.saveError
        visible: text.length > 0
        color: Theme.color.dangerText
        textStyle: Theme.text.caption
        horizontalAlignment: Text.AlignLeft
        wrapMode: Text.WordWrap
    }

    ToastBanner {
        objectName: "proxyRestartNotice"
        shown: !root.onboardingModal && root.settingsModel.proxySettingsDirty
        Layout.fillWidth: true
        text: qsTr("Restart the application for these changes to take effect.")
    }

    FormSection {
        objectName: "defaultProxySection"
        Layout.fillWidth: true
        surfaceLevel: root.onboardingModal ? 1 : 0
        title: qsTr("Default proxy")
        description: qsTr("Route peer connections through a SOCKS5 proxy. IPv4, IPv6, and Tor connections are supported.")

        SwitchRow {
            Layout.fillWidth: true
            dividerColor: Theme.color.surfaceDivider
            title: qsTr("Enable")
            titleWrap: true
            supportingText: root.proxyStatus.infoText || ""
            enabled: root.proxyCanEdit && !root.awaitingApply
            switchObjectName: "proxyEnableSwitch"
            checked: root.draftProxyEnabled
            onToggled: {
                root.draftProxyEnabled = checked
                root.saveError = ""
            }
        }

        TextFieldRow {
            id: proxyAddressRow
            objectName: "proxyAddressRow"
            Layout.fillWidth: true
            title: qsTr("Proxy location")
            titleWrap: true
            stacksTrailingItem: root.width < 520 || Theme.textScale > 1.25
            enabled: root.draftProxyEnabled && root.proxyCanEdit && !root.awaitingApply
            fieldObjectName: "proxyAddressInput"
            fieldWidth: 220
            fieldBackgroundColor: Theme.color.surface(root.onboardingModal ? 3 : 2)
            text: root.draftProxyAddress
            placeholderText: root.defaultProxy
            errorText: root.draftProxyEnabled ? root.draftProxyValidationError : ""
            showDivider: false
            onTextEdited: function(text) { root.updateProxyAddress(text) }
            onEditingFinished: root.updateProxyAddress(proxyAddressRow.field.text)
        }
    }

    FormSection {
        objectName: "torProxySection"
        Layout.fillWidth: true
        surfaceLevel: root.onboardingModal ? 1 : 0
        title: qsTr("Tor proxy")
        description: qsTr("Route Tor connections through a dedicated SOCKS5 proxy.")

        SwitchRow {
            Layout.fillWidth: true
            dividerColor: Theme.color.surfaceDivider
            title: qsTr("Enable")
            titleWrap: true
            supportingText: root.onionStatus.infoText || ""
            enabled: root.onionCanEdit && !root.awaitingApply
            switchObjectName: "torEnableSwitch"
            checked: root.draftTorEnabled
            onToggled: {
                root.draftTorEnabled = checked
                root.saveError = ""
            }
        }

        TextFieldRow {
            id: torAddressRow
            objectName: "torAddressRow"
            Layout.fillWidth: true
            title: qsTr("Proxy location")
            titleWrap: true
            stacksTrailingItem: root.width < 520 || Theme.textScale > 1.25
            enabled: root.draftTorEnabled && root.onionCanEdit && !root.awaitingApply
            fieldObjectName: "torAddressInput"
            fieldWidth: 220
            fieldBackgroundColor: Theme.color.surface(root.onboardingModal ? 3 : 2)
            text: root.draftTorAddress
            placeholderText: root.defaultProxy
            errorText: root.draftTorEnabled ? root.draftTorValidationError : ""
            showDivider: false
            onTextEdited: function(text) { root.updateTorAddress(text) }
            onEditingFinished: root.updateTorAddress(torAddressRow.field.text)
        }
    }

    PrimaryButton {
        objectName: "proxySettingsSaveButton"
        Layout.alignment: Qt.AlignRight
        Layout.minimumWidth: 140
        Layout.preferredWidth: Math.max(140, implicitWidth)
        text: qsTr("Save")
        enabled: root.canSaveProxyDraft
        onClicked: root.save()
    }

    AlertPopup {
        id: discardProxyChangesPopup
        objectName: "discardProxyChangesPopup"
        parent: Overlay.overlay
        title: qsTr("Discard changes?")
        message: qsTr("This will discard your proxy settings changes.")
        messageObjectName: "discardProxyChangesMessage"

        AlertAction {
            text: qsTr("Cancel")
            role: AlertAction.Cancel
            buttonObjectName: "discardProxyChangesCancelButton"
            onTriggered: root.exitCancelled()
        }

        AlertAction {
            text: qsTr("Save")
            role: AlertAction.Neutral
            buttonObjectName: "discardProxyChangesSaveButton"
            enabled: root.canSaveProxyDraft
            onTriggered: root.commitProxyDraft()
        }

        AlertAction {
            text: qsTr("Discard")
            role: AlertAction.Destructive
            buttonObjectName: "discardProxyChangesConfirmButton"
            onTriggered: {
                root.resetProxyDraft()
                root.exitAllowed()
                root.closeRequested()
            }
        }
    }
}
