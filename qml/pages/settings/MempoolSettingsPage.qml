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
    objectName: "mempoolSettingsPage"
    title: qsTr("Mempool information")
    showBackButton: false

    readonly property var maxMempoolStatus: (ApplicationModels.optionsModel.coreSettingStatuses || ({})).maxmempool || ({})
    property string mempoolSizeText: String(ApplicationModels.optionsModel.maxMempoolSizeMB)
    readonly property string mempoolError: ApplicationModels.optionsModel.mempoolError || ""

    Connections {
        target: ApplicationModels.optionsModel
        function onMaxMempoolSizeMBChanged() {
            root.mempoolSizeText = String(ApplicationModels.optionsModel.maxMempoolSizeMB)
            mempoolSizeRow.syncFromText()
        }
    }

    function formatMegabytes(valueMb) {
        const rounded = Math.round(valueMb)
        const decimals = Math.abs(valueMb - rounded) < 0.005 ? 0 : 2
        return qsTr("%1 MB").arg(LocaleFormat.latinDigits(Number(valueMb).toLocaleString(Qt.locale(LocaleFormat.name), "f", decimals)))
    }

    ToastBanner {
        objectName: "mempoolRestartNotice"
        shown: ApplicationModels.optionsModel.mempoolSettingsDirty
        Layout.fillWidth: true
        text: qsTr("Restart the application for these changes to take effect.")
    }

    FormSection {
        objectName: "mempoolSummarySection"
        Layout.fillWidth: true
        title: qsTr("Mempool")

        ValueRow {
            objectName: "mempoolTransactionsRow"
            Layout.fillWidth: true
            title: qsTr("Transactions")
            value: LocaleFormat.latinDigits(Number(ApplicationModels.nodeModel.mempoolTransactionCount).toLocaleString(Qt.locale(LocaleFormat.name), "f", 0))
        }

        ValueRow {
            objectName: "mempoolMemoryUsedRow"
            Layout.fillWidth: true
            title: qsTr("Memory used")
            value: qsTr("%1 / %2")
                .arg(root.formatMegabytes(ApplicationModels.nodeModel.mempoolUsageMB))
                .arg(root.formatMegabytes(ApplicationModels.nodeModel.mempoolMaxUsageMB))
        }

        TextFieldRow {
            id: mempoolSizeRow
            objectName: "mempoolSizeLimitRow"
            Layout.fillWidth: true
            title: qsTr("Mempool size limit (MB)")
            titleWrap: true
            stacksTrailingItem: root.width < 460 || Theme.textScale > 1.25
            enabled: ApplicationModels.optionsModel.settingsReady !== false
                && !ApplicationModels.optionsModel.settingsPending
                && root.maxMempoolStatus.canEdit !== false
            fieldObjectName: "mempoolSizeLimitInput"
            fieldWidth: 100
            fieldBackgroundColor: Theme.color.surface2
            text: root.mempoolSizeText
            errorText: root.mempoolError
            supportingText: root.mempoolError.length === 0
                ? root.maxMempoolStatus.infoText || ""
                : ""
            showDivider: false
            onTextEdited: function(text) {
                root.mempoolSizeText = text
            }
            onEditingFinished: {
                // Quit takes focus away; drop unconfirmed edits during shutdown (#1114).
                if (ApplicationModels.nodeModel && ApplicationModels.nodeModel.shutdownRequested) return
                ApplicationModels.optionsModel.setMaxMempoolSizeText(mempoolSizeRow.field.text)
            }
        }
    }

    Binding {
        target: ApplicationModels.nodeModel
        property: "mempoolInfoPollingActive"
        value: root.visible
        restoreMode: Binding.RestoreBindingOrValue
    }
    // Qt may destroy the binding without a final visible=false update.
    Component.onDestruction: ApplicationModels.nodeModel.mempoolInfoPollingActive = false
}
