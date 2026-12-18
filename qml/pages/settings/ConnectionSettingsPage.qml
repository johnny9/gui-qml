// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Layouts 1.15

import "../../controls"
import "../../components"

SettingsPage {
    id: root
    objectName: "connectionSettingsPage"
    title: qsTr("Connection")
    showBackButton: false

    required property var settingsModel
    property bool onboardingModal: false
    readonly property var listenStatus: (settingsModel.coreSettingStatuses || ({})).listen || ({})
    readonly property var natpmpStatus: (settingsModel.coreSettingStatuses || ({})).natpmp || ({})
    readonly property var serverStatus: (settingsModel.coreSettingStatuses || ({})).server || ({})
    readonly property string connectionError: !root.onboardingModal && settingsModel.connectionError ? settingsModel.connectionError : ""

    ToastBanner {
        objectName: "connectionRestartNotice"
        shown: !root.onboardingModal && (root.settingsModel.connectionSettingsDirty || root.settingsModel.proxySettingsDirty)
        Layout.fillWidth: true
        text: qsTr("Restart the application for these changes to take effect.")
    }

    CoreText {
        objectName: "connectionSettingsError"
        Layout.fillWidth: true
        visible: root.connectionError.length > 0
        text: root.connectionError
        color: Theme.color.dangerText
        textStyle: Theme.text.caption
        horizontalAlignment: Text.AlignLeft
        wrap: true
    }

    FormSection {
        Layout.fillWidth: true
        title: qsTr("Incoming connections")
        surfaceLevel: root.onboardingModal ? 1 : 0

        SwitchRow {
            objectName: "listenSettingRow"
            Layout.fillWidth: true
            title: qsTr("Enable listening")
            dividerColor: Theme.color.surfaceDivider
            description: qsTr("Allow incoming peer connections.")
            supportingText: root.listenStatus.infoText || ""
            enabled: root.listenStatus.canEdit !== false
            switchObjectName: "listenSwitch"
            checked: root.settingsModel.listen
            onToggled: root.settingsModel.listen = checked
        }

        SwitchRow {
            objectName: "natpmpSettingRow"
            Layout.fillWidth: true
            title: qsTr("Map port using NAT-PMP")
            dividerColor: Theme.color.surfaceDivider
            supportingText: root.natpmpStatus.infoText || ""
            enabled: root.natpmpStatus.canEdit !== false
            switchObjectName: "natpmpSwitch"
            checked: root.settingsModel.natpmp
            onToggled: root.settingsModel.natpmp = checked
        }

        SwitchRow {
            objectName: "serverSettingRow"
            Layout.fillWidth: true
            title: qsTr("Enable RPC server")
            supportingText: root.serverStatus.infoText || ""
            enabled: root.serverStatus.canEdit !== false
            showDivider: false
            switchObjectName: "serverSwitch"
            checked: root.settingsModel.server
            onToggled: root.settingsModel.server = checked
        }
    }

    FormSection {
        Layout.fillWidth: true
        title: qsTr("Privacy")
        surfaceLevel: root.onboardingModal ? 1 : 0

        ListRow {
            objectName: "proxySettingsRow"
            Layout.fillWidth: true
            title: qsTr("Proxy settings")
            description: qsTr("Route peer and Tor connections through SOCKS5 proxies.")
            showDivider: false
            showsDisclosureIndicator: true
            onClicked: root.navigationStack.push(proxyPage)
        }
    }

    Component {
        id: proxyPage

        ProxySettingsPage {
            settingsModel: root.settingsModel
            onboardingModal: root.onboardingModal
            onCloseRequested: root.navigationStack.pop()
        }
    }
}
