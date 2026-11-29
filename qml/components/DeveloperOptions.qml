// Copyright (c) 2022 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import org.bitcoincore.qt 1.0
import QtQuick.Layouts 1.15
import "../controls"

ColumnLayout {
    id: root
    property SettingsEditorModel editor: null
    readonly property SettingsEntryModel cacheEntry: editor ? editor.entry("dbcache") : null
    readonly property SettingsEntryModel threadsEntry: editor ? editor.entry("par") : null
    property bool showRestartNotice: false
    property int surfaceLevel: 0

    spacing: Theme.space.xxl

    ToastBanner {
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
            dividerColor: Theme.color.surface(root.surfaceLevel + 2)
            enabled: root.cacheEntry ? root.cacheEntry.editable : false
            supportingText: root.cacheEntry ? root.cacheEntry.information : ""
            errorText: root.cacheEntry ? root.cacheEntry.error : ""
            fieldObjectName: "developerDbcacheField"
            fieldWidth: 88
            maximumLength: 32769
            text: root.cacheEntry ? root.cacheEntry.text : ""
            onTextEdited: function(text) { if (root.cacheEntry) root.cacheEntry.editText(text) }
        }

        TextFieldRow {
            id: scriptThreadsRow
            Layout.fillWidth: true
            title: qsTr("Script verification threads")
            showDivider: false
            enabled: root.threadsEntry ? root.threadsEntry.editable : false
            supportingText: root.threadsEntry ? root.threadsEntry.information : ""
            errorText: root.threadsEntry ? root.threadsEntry.error : ""
            fieldObjectName: "developerScriptThreadsField"
            fieldWidth: 88
            maximumLength: 32769
            text: root.threadsEntry ? root.threadsEntry.text : ""
            onTextEdited: function(text) { if (root.threadsEntry) root.threadsEntry.editText(text) }
        }
    }
}
