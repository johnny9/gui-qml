// Copyright (c) 2022-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import org.bitcoincore.qt 1.0
import QtQuick.Layouts 1.15
import "../controls"

ColumnLayout {
    id: root
    property bool showRestartNotice: false
    property int surfaceLevel: 0

    readonly property var coreStatuses: ApplicationModels.optionsModel ? (ApplicationModels.optionsModel.coreSettingStatuses || ({})) : ({})
    readonly property var dbcacheStatus: coreStatuses.dbcache || ({})
    readonly property var threadsStatus: coreStatuses.par || ({})
    property string dbcacheText: ApplicationModels.optionsModel ? String(ApplicationModels.optionsModel.dbcacheSizeMiB) : ""
    property string scriptThreadsText: ApplicationModels.optionsModel ? String(ApplicationModels.optionsModel.scriptThreads) : ""

    Connections {
        target: ApplicationModels.optionsModel
        function onDbcacheSizeMiBChanged() {
            root.dbcacheText = String(ApplicationModels.optionsModel.dbcacheSizeMiB)
            dbcacheRow.syncFromText()
        }
        function onScriptThreadsChanged() {
            root.scriptThreadsText = String(ApplicationModels.optionsModel.scriptThreads)
            scriptThreadsRow.syncFromText()
        }
    }

    spacing: Theme.space.xxl

    ToastBanner {
        objectName: "developerRestartNotice"
        shown: root.showRestartNotice
        Layout.fillWidth: true
        text: qsTr("Restart the application for these changes to take effect.")
    }

    FormSection {
        objectName: "developerSettingsSection"
        Layout.fillWidth: true
        surfaceLevel: root.surfaceLevel

        TextFieldRow {
            id: dbcacheRow
            Layout.fillWidth: true
            title: qsTr("Database cache size (MiB)")
            titleWrap: true
            stacksTrailingItem: root.width < 460 || Theme.textScale > 1.25
            dividerColor: Theme.color.surfaceDivider
            enabled: ApplicationModels.optionsModel !== null && root.dbcacheStatus.canEdit !== false
            supportingText: root.dbcacheStatus.infoText || ""
            errorText: ApplicationModels.optionsModel ? (ApplicationModels.optionsModel.dbcacheError || "") : ""
            fieldObjectName: "developerDbcacheField"
            fieldWidth: 100
            fieldBackgroundColor: Theme.color.surface(root.surfaceLevel + 2)
            text: root.dbcacheText
            onTextEdited: function(text) {
                root.dbcacheText = text
            }
            onEditingFinished: {
                if (!ApplicationModels.optionsModel) return
                if (ApplicationModels.nodeModel && ApplicationModels.nodeModel.shutdownRequested) return
                ApplicationModels.optionsModel.setDbcacheSizeText(dbcacheRow.field.text)
            }
        }

        TextFieldRow {
            id: scriptThreadsRow
            Layout.fillWidth: true
            title: qsTr("Script verification threads")
            titleWrap: true
            stacksTrailingItem: root.width < 460 || Theme.textScale > 1.25
            showDivider: false
            enabled: ApplicationModels.optionsModel !== null && root.threadsStatus.canEdit !== false
            supportingText: root.threadsStatus.infoText || ""
            errorText: ApplicationModels.optionsModel ? (ApplicationModels.optionsModel.scriptThreadsError || "") : ""
            fieldObjectName: "developerScriptThreadsField"
            fieldWidth: 100
            fieldBackgroundColor: Theme.color.surface(root.surfaceLevel + 2)
            text: root.scriptThreadsText
            onTextEdited: function(text) {
                root.scriptThreadsText = text
            }
            onEditingFinished: {
                if (!ApplicationModels.optionsModel) return
                if (ApplicationModels.nodeModel && ApplicationModels.nodeModel.shutdownRequested) return
                ApplicationModels.optionsModel.setScriptThreadsText(scriptThreadsRow.field.text)
            }
        }
    }
}
