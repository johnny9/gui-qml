// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
import QtQuick 2.15
import org.bitcoincore.qt 1.0
import "../controls"

AlertPopup {
    id: root
    objectName: "receiveEditorClosePrompt"
    property PaymentRequestEditorModel editor: null
    property bool active: true
    shown: root.active && editor !== null && editor.closePrompt !== null
    title: qsTr("Save this request before closing?")
    message: qsTr("You have unsaved edits to this payment request.")
    tone: AlertPopup.Default
    escapeAction: keepAction
    actionList: [keepAction, discardAction, confirmAction]
    onCloseRequested: root.answer(TextEditClosePrompt.KeepEditing)
    function answer(choice) {
        if (root.editor && root.editor.closePrompt) root.editor.closePrompt.answer(choice)
    }
    AlertAction {
        id: keepAction
        text: qsTr("Keep editing")
        role: AlertAction.Cancel
        buttonObjectName: root.visible ? "receiveKeepEditingButton" : ""
    }
    AlertAction {
        id: discardAction
        text: qsTr("Discard")
        role: AlertAction.Neutral
        buttonObjectName: root.visible ? "receiveDiscardCloseButton" : ""
        closesPopup: false
        onTriggered: root.answer(TextEditClosePrompt.Discard)
    }
    AlertAction {
        id: confirmAction
        text: qsTr("Save")
        role: AlertAction.Normal
        enabled: root.editor !== null && root.editor.canSaveFromClosePrompt
        buttonObjectName: root.visible ? "receiveSaveCloseButton" : ""
        closesPopup: false
        onTriggered: root.answer(TextEditClosePrompt.Save)
    }
}
