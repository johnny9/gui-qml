// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Controls 2.15
import QtQuick.Layouts 1.15
import org.bitcoincore.qt 1.0
import "../../controls"

ColumnLayout {
    id: fields
    required property bool watchOnly
    required property string nameError
    required property bool xpubChecked
    required property bool validXpub
    property WalletCreationModel editor: null
    property bool creating: false
    signal nameEdited()
    signal nameInputEdited(string value)
    signal keyEdited(string value)
    signal encryptionToggled(bool value)
    property WalletLifecycleOperation operation: null
    property string submissionError: ""
    signal submitRequested()
    property bool showOperationErrorDetails: false
    property alias walletName: nameEntry.text
    property alias encryptWallet: encryptCheck.checked
    property alias passwordText: passwordEntry.text
    property alias confirmText: confirmEntry.text
    readonly property bool passwordLossAcknowledged: acknowledgement.checked
    readonly property bool unencryptedWalletAcknowledged: unencryptedAcknowledgement.checked

    function clearSecrets() {
        passwordEntry.text = ""
        passwordEntry.passwordVisible = false
        confirmEntry.text = ""
        confirmEntry.passwordVisible = false
    }
    function openUnencryptedWarning() {
        unencryptedWarning.open()
    }

    spacing: 16

    LabeledTextField {
        id: nameEntry
        objectName: "createWalletNameEntry"
        Layout.fillWidth: true
        label: qsTr("Wallet name")
        fieldObjectName: "createWalletNameInput"
        placeholderText: qsTr("Eg. My bitcoin wallet...")
        supportingText: qsTr("You cannot change this later.")
        fieldSurface: true
        labelSpacing: 6
        messageSpacing: 8
        fieldBackgroundColor: Theme.color.surface2
        errorText: fields.nameError
        onTextEdited: {
            fields.nameEdited()
            fields.nameInputEdited(nameEntry.text)
        }
    }

    Separator {
        Layout.fillWidth: true
        Layout.topMargin: Theme.space.xs
        Layout.bottomMargin: Theme.space.xs
    }

    CoreText {
        visible: !fields.watchOnly
        Layout.fillWidth: true
        text: qsTr("SECURITY")
        color: Theme.color.neutral7
        textStyle: Theme.text.captionStrong
        horizontalAlignment: Text.AlignLeft
    }

    CheckBox {
        id: encryptCheck
        objectName: "createWalletEncryptCheckBox"
        visible: !fields.watchOnly
        Layout.fillWidth: true
        text: qsTr("Encrypt this wallet with a strong password.")
        description: qsTr("Recommended")
        checked: true
        onCheckedChanged: {
            fields.encryptionToggled(checked)
            if (!checked) acknowledgement.checked = false
            if (checked) unencryptedAcknowledgement.checked = false
        }
    }

    PasswordTextField {
        id: passwordEntry
        dropsLineEndings: true
        objectName: "createWalletPasswordEntry"
        visible: !fields.watchOnly && encryptCheck.checked
        Layout.fillWidth: true
        label: qsTr("Password")
        fieldObjectName: "createWalletPasswordInput"
        placeholderText: qsTr("Enter password…")
        fieldSurface: true
        labelSpacing: 6
        messageSpacing: 8
        fieldBackgroundColor: Theme.color.surface2

    }
    PasswordTextField {
        id: confirmEntry
        dropsLineEndings: true
        objectName: "createWalletConfirmPasswordEntry"
        visible: !fields.watchOnly && encryptCheck.checked
        Layout.fillWidth: true
        label: qsTr("Confirm password")
        fieldObjectName: "createWalletPasswordRepeatInput"
        placeholderText: qsTr("Enter password again…")
        fieldSurface: true
        labelSpacing: 6
        messageSpacing: 8
        fieldBackgroundColor: Theme.color.surface2
        errorText: text.length > 0 && passwordEntry.text !== text
            ? qsTr("Passwords don't match") : ""

    }

    // Consent in a form is a checkbox.
    CheckBox {
        id: acknowledgement
        objectName: "createWalletPasswordConfirmToggle"
        visible: !fields.watchOnly && encryptCheck.checked
        Layout.fillWidth: true
        text: qsTr("I understand that if I lose or forget this password I will lose access to the bitcoin stored in this wallet.")
    }

    CheckBox {
        id: unencryptedAcknowledgement
        objectName: "createWalletUnencryptedConfirmToggle"
        visible: !fields.watchOnly && !encryptCheck.checked
        Layout.fillWidth: true
        text: qsTr("I understand this wallet will be unencrypted. Anyone with access to its file may be able to spend my bitcoin. If I set a password later, I will need to make a fresh backup.")
    }

    LabeledTextArea {
        id: xpubEntry
        objectName: "createWalletXpubEntry"
        visible: fields.watchOnly
        Layout.fillWidth: true
        //: Label of the watch-only import field. "xpub" is a standard term.
        label: qsTr("Extended public key or descriptors")
        inputObjectName: "watchOnlyXpubInput"
        maximumInputHeight: 200
        textStyle: Theme.text.monoDescription
        //: "listdescriptors" is a Bitcoin Core command and is not translated.
        placeholderText: qsTr("Paste descriptors one per line, the output of listdescriptors, or an xpub…")
        supportingText: fields.editor ? fields.editor.importSummary : ""
        fieldSurface: true
        labelSpacing: 6
        messageSpacing: 8
        fieldBackgroundColor: Theme.color.surface2
        errorText: text.trim().length > 0 && fields.xpubChecked && !fields.validXpub && fields.editor
            ? fields.editor.extendedPublicKey.error : ""
        onTextEdited: fields.keyEdited(xpubEntry.text)
    }

    DescriptorHighlighter {
        objectName: "watchOnlyImportHighlighter"
        textDocument: fields.watchOnly ? xpubEntry.field.textDocument : null
        scriptColor: Theme.color.accentText
        originColor: Theme.color.neutral7
        keyColor: Theme.color.neutral9
        keyAlternateColor: Theme.color.neutral7
        pathColor: Theme.color.infoText
        checksumColor: Theme.color.neutral6
        jsonNameColor: Theme.color.infoText
        jsonValueColor: Theme.color.neutral8
        errorColor: Theme.color.tint(Theme.color.danger)
        errorLine: fields.editor && xpubEntry.errorText.length > 0 ? fields.editor.importErrorLine : -1
    }

    // What each key imports, when there is more than one line to show.
    Column {
        id: importRows
        objectName: "watchOnlyImportRows"
        // Columns take the widest row's width, so they line up.
        function columnWidth(column) {
            let width = 0
            for (let i = 0; i < rowRepeater.count; ++i) {
                const item = rowRepeater.itemAt(i)
                if (item) width = Math.max(width, item[column])
            }
            return width
        }
        readonly property int columnSpacing: 12
        readonly property real typeWidth: columnWidth("typeWidth")
        readonly property real coverageWidth: columnWidth("coverageWidth")
        readonly property real createdWidth: columnWidth("createdWidth")
        readonly property real inactiveWidth: columnWidth("inactiveWidth")
        readonly property real labelsWidth: typeWidth + coverageWidth
            + (createdWidth > 0 ? createdWidth + columnSpacing : 0)
            + (inactiveWidth > 0 ? inactiveWidth + columnSpacing : 0)
        // Below this a key elides to little more than its ellipsis, so it gets its own line.
        readonly property bool keysOnOwnLine: width - labelsWidth - 2 * columnSpacing < keyMetrics.width
        visible: fields.watchOnly && fields.validXpub && fields.editor !== null
            && fields.editor.importKind !== WalletCreationModel.ExtendedKeyImport
        Layout.fillWidth: true
        Layout.preferredWidth: 1
        spacing: 4

        TextMetrics {
            id: keyMetrics
            font.family: Theme.text.monoCaption.family
            font.weight: Theme.text.monoCaption.weight
            font.pixelSize: Theme.text.monoCaption.pixelSize
            text: "[d34db33f/84h/0h/0h]"
        }

        Repeater {
            id: rowRepeater
            model: importRows.visible ? fields.editor.importRows : []
            ColumnLayout {
                id: importRow
                required property var modelData
                required property int index
                readonly property bool inactive: importRow.modelData.ranged && !importRow.modelData.active
                readonly property real typeWidth: typeText.implicitWidth
                readonly property real coverageWidth: coverageText.implicitWidth
                readonly property real createdWidth: createdText.text.length > 0 ? createdText.implicitWidth : 0
                readonly property real inactiveWidth: inactive ? inactivePill.implicitWidth : 0
                objectName: "watchOnlyImportRow_" + importRow.index
                width: importRows.width
                spacing: 0

                RowLayout {
                    Layout.fillWidth: true
                    spacing: importRows.columnSpacing
                    CoreText {
                        id: typeText
                        Layout.preferredWidth: importRows.typeWidth
                        text: importRow.modelData.addressType
                        color: Theme.color.neutral8
                        textStyle: Theme.text.caption
                        wrap: false
                        horizontalAlignment: Text.AlignLeft
                    }
                    CoreText {
                        objectName: "watchOnlyImportRowKey"
                        visible: !importRows.keysOnOwnLine
                        Layout.fillWidth: true
                        Layout.preferredWidth: 1
                        text: importRow.modelData.key
                        color: Theme.color.neutral7
                        textStyle: Theme.text.monoCaption
                        wrap: false
                        elide: Text.ElideMiddle
                        horizontalAlignment: Text.AlignLeft
                    }
                    CoreText {
                        id: coverageText
                        objectName: "watchOnlyImportRowCoverage"
                        Layout.preferredWidth: importRows.coverageWidth
                        text: !importRow.modelData.ranged ? qsTr("single address")
                            : importRow.modelData.receive && importRow.modelData.change ? qsTr("receive and change")
                            : importRow.modelData.receive ? qsTr("receive") : qsTr("change")
                        color: Theme.color.neutral7
                        textStyle: Theme.text.caption
                        wrap: false
                        horizontalAlignment: Text.AlignLeft
                    }
                    CoreText {
                        id: createdText
                        objectName: "watchOnlyImportRowCreated"
                        visible: importRows.createdWidth > 0
                        Layout.preferredWidth: importRows.createdWidth
                        text: importRow.modelData.created
                        color: Theme.color.neutral7
                        textStyle: Theme.text.caption
                        wrap: false
                        horizontalAlignment: Text.AlignLeft
                    }
                    StatusPill {
                        id: inactivePill
                        objectName: "watchOnlyImportRowInactive"
                        visible: importRow.inactive
                        text: qsTr("Not active")
                        showDot: false
                    }
                    Item {
                        visible: importRows.keysOnOwnLine
                        Layout.fillWidth: true
                    }
                }
                CoreText {
                    objectName: "watchOnlyImportRowKeyLine"
                    visible: importRows.keysOnOwnLine
                    Layout.fillWidth: true
                    text: importRow.modelData.key
                    color: Theme.color.neutral7
                    textStyle: Theme.text.monoCaption
                    wrap: false
                    elide: Text.ElideMiddle
                    horizontalAlignment: Text.AlignLeft
                }
            }
        }
    }

    FormSection {
        objectName: "watchOnlyAddressType"
        visible: fields.watchOnly && fields.editor !== null && fields.editor.needsAddressType
        enabled: !fields.creating
        Layout.fillWidth: true
        showBackground: false
        title: qsTr("Which addresses does this key use?")
        description: qsTr("An xpub does not say. Check the wallet it came from.")
        rowSpacing: 10
        // Keep repeated options in a Column positioner, not FormSection's ColumnLayout:
        // a Repeater inside a Quick Layout crashes on Qt 6.4 (QTBUG-111792).
        Column {
            id: watchOnlyAddressTypeColumn
            Layout.fillWidth: true
            Layout.preferredWidth: parent ? parent.width : 0
            spacing: 10
            Repeater {
                model: fields.editor ? fields.editor.addressTypeOptions : []
                OptionButton {
                    required property var modelData
                    objectName: "watchOnlyAddressType_" + modelData.id
                    width: watchOnlyAddressTypeColumn.width
                    surfaceSelectionStyle: true
                    baseSurfaceColor: Theme.color.surface2
                    text: modelData.label
                    selected: fields.editor !== null && fields.editor.addressType === modelData.id
                    onClicked: if (fields.editor) fields.editor.chooseAddressType(modelData.id)
                }
            }
        }
    }

    FormSection {
        objectName: "watchOnlyBirthDate"
        visible: fields.watchOnly && fields.editor !== null && fields.editor.needsBirthDate
        enabled: !fields.creating
        Layout.fillWidth: true
        showBackground: false
        title: qsTr("When was this wallet created?")
        rowSpacing: 10
        Column {
            id: watchOnlyBirthDateColumn
            Layout.fillWidth: true
            Layout.preferredWidth: parent ? parent.width : 0
            spacing: 10
            Repeater {
                // The model orders the periods and says which the node has blocks for.
                model: fields.editor ? fields.editor.birthOptions : []
                OptionButton {
                    required property var modelData
                    readonly property var labels: ({
                        "month": { "text": qsTr("In the last month"),
                                   "description": qsTr("Fastest. Finds transactions from the last 31 days.") },
                        "year": { "text": qsTr("In the last year"),
                                  "description": qsTr("Finds transactions from the last 12 months.") },
                        "unknown": { "text": qsTr("Earlier, or not sure"),
                                     "description": qsTr("Searches the whole blockchain. This can take hours.") },
                        //: %1 is the date of the oldest block this node has.
                        "kept": { "text": qsTr("Since %1").arg(LocaleFormat.formatDate(new Date(modelData.time * 1000), LocaleFormat.longDatePattern)),
                                  "description": qsTr("Finds transactions since the oldest block this node has. Earlier ones won't show.") }
                    })
                    objectName: "watchOnlyBirth_" + modelData.choice
                    width: watchOnlyBirthDateColumn.width
                    enabled: modelData.available
                    surfaceSelectionStyle: true
                    baseSurfaceColor: Theme.color.surface2
                    text: labels[modelData.choice].text
                    description: modelData.available ? labels[modelData.choice].description
                        : qsTr("This node doesn't have the blocks from then, so it can't find those transactions.")
                    selected: modelData.available && fields.editor !== null && fields.editor.birthPeriod === modelData.period
                    onClicked: if (fields.editor) fields.editor.chooseBirthPeriod(modelData.period)
                }
            }
        }
    }

    CoreText {
        objectName: "createWalletFormErrorText"
        visible: text.length > 0
        Layout.fillWidth: true
        text: fields.submissionError.length > 0 ? fields.submissionError : fields.operation ? fields.operation.error.message : ""
        color: Theme.color.dangerText
        textStyle: Theme.text.caption
        wrapMode: Text.WordWrap
        horizontalAlignment: Text.AlignLeft
    }

    // A watch-only import rescans the blockchain from its oldest date.
    RowLayout {
        objectName: "watchOnlyScanProgress"
        visible: fields.watchOnly && fields.operation !== null && fields.operation.phase === WalletLifecycleOperation.SettingUp
        Layout.fillWidth: true
        spacing: 8
        SpinningIndicator {
            Layout.alignment: Qt.AlignTop
            running: parent.visible
            color: Theme.color.neutral7
        }
        CoreText {
            objectName: "watchOnlyScanNote"
            Layout.fillWidth: true
            text: fields.operation !== null && fields.operation.progress >= 0
                //: %1 is how much of the blockchain has been searched, in percent.
                ? qsTr("Looking for this wallet's transactions, %1% done.").arg(fields.operation.progress)
                : qsTr("Looking for this wallet's transactions. This can take a while.")
            color: Theme.color.neutral7
            textStyle: Theme.text.caption
            wrapMode: Text.WordWrap
            horizontalAlignment: Text.AlignLeft
        }
    }

    WalletLifecycleOperationWarnings {
        Layout.fillWidth: true
        operation: fields.operation
        summaryObjectName: "createWalletFormWarningText"
    }

    LinkButton {
        objectName: "walletOperationErrorDetailsButton"
        visible: fields.nameError.length === 0 && operationErrorDetails.count > 0
        text: fields.showOperationErrorDetails ? qsTr("Hide error details") : qsTr("Show error details")
        onClicked: fields.showOperationErrorDetails = !fields.showOperationErrorDetails
    }

    ListView {
        id: operationErrorDetails
        objectName: "walletOperationErrorDetails"
        Layout.fillWidth: true
        Layout.preferredHeight: visible ? 120 : 0
        visible: fields.showOperationErrorDetails && fields.nameError.length === 0 && count > 0
        model: fields.operation ? fields.operation.errorDetails : null
        clip: true
        reuseItems: true
        cacheBuffer: 0
        delegate: CoreText {
            required property string content
            width: operationErrorDetails.width
            text: content
            textFormat: Text.PlainText
            textStyle: Theme.text.caption
            horizontalAlignment: Text.AlignLeft
            wrapMode: Text.WordWrap
        }
    }

    AlertPopup {
        id: unencryptedWarning
        objectName: "createWalletUnencryptedWarning"
        parent: Overlay.overlay
        title: qsTr("Create without encryption?")
        message: qsTr("This wallet file will be unencrypted. Anyone with access to it may be able to spend your bitcoin. You can set a password later in Wallet settings, but you will need to make a fresh backup afterward.")
        returnAction: warningCancelAction
        AlertAction {
            id: warningCancelAction
            text: qsTr("Cancel")
            role: AlertAction.Cancel
            buttonObjectName: "createWalletWarningCancelButton"
        }
        AlertAction {
            text: qsTr("Create wallet")
            role: AlertAction.Normal
            buttonObjectName: "createWalletWarningConfirmButton"
            onTriggered: fields.submitRequested()
        }
    }
}
