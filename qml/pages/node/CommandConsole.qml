// Copyright (c) 2024-2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Controls 2.15
import QtQuick.Layouts 1.15
import org.bitcoincore.qt 1.0
import "../../controls"

Page {
    id: root
    objectName: "commandConsole"
    signal back()
    background: Rectangle {
        color: Theme.color.surface1
        radius: Theme.radius.card
    }
    clip: true

    // Theme-aware palette for model-generated inline spans (welcome links and
    // JSON keys). Row-level colours are applied by QML so the
    // output follows the design-system IDs.
    readonly property color consoleRequestColor: Theme.color.infoText
    readonly property color consoleReplyColor:   Theme.color.neutral9
    readonly property color consoleTimeColor:    Theme.color.neutral7
    readonly property color consoleKeyColor:     Theme.color.syntaxKey
    readonly property int minimumOutputFontPixelSize: 10
    readonly property int maximumOutputFontPixelSize: 18
    property int outputFontPixelSize: Theme.text.caption.pixelSize
    property string searchText: ""
    property string commandDraft: ""
    readonly property alias searchResultCount: outputView.searchResultCount
    readonly property alias currentSearchResultIndex: outputView.currentSearchResultIndex

    function showNextSearchResult() {
        outputView.showNextSearchResult()
    }

    function showPreviousSearchResult() {
        outputView.showPreviousSearchResult()
    }

    // True while this view's tab is the selected one. As a persistent StackLayout
    // child, the console is never destroyed on tab changes, and its autocomplete
    // Popup renders in the window overlay layer, so it is not hidden along with
    // the view. The embedder binds this to its tab's checked state; when the tab
    // is left, dismiss the popup so it cannot linger over the newly selected tab.
    property bool tabActive: true
    onTabActiveChanged: if (!tabActive) { autocompletePopup.close(); outputMenu.close() }

    Binding { target: ApplicationModels.rpcConsoleModel; property: "requestColor"; value: root.consoleRequestColor }
    Binding { target: ApplicationModels.rpcConsoleModel; property: "replyColor"; value: root.consoleReplyColor }
    Binding { target: ApplicationModels.rpcConsoleModel; property: "errorColor"; value: Theme.color.dangerText }
    Binding { target: ApplicationModels.rpcConsoleModel; property: "keyColor"; value: root.consoleKeyColor }
    // Focus the command input when the console becomes the active view, so the
    // user can type immediately. Mirrors Core's RPCConsole, which focuses its
    // line edit when the Console tab is activated. Desktop only: on mobile this
    // would raise the on-screen keyboard over the output before the user chose to
    // type. onVisibleChanged covers the desktop nav-bar tab (a StackLayout child
    // whose visibility toggles); the deferred check in onCompleted covers being
    // pushed onto a StackView, where visible is already true at completion. The
    // deferral lets a StackLayout apply its hidden-tab visibility first, so an
    // inactive tab cannot steal focus at startup.
    function focusInput() {
        if (AppMode.isDesktop)
            inputField.forceActiveFocus()
    }
    onVisibleChanged: if (visible) focusInput()

    Component.onCompleted: {
        Qt.callLater(function() { if (root.visible) root.focusInput() })
    }

    readonly property string clearOutputShortcut: Qt.platform.os === "osx" ? "Meta+L" : "Ctrl+L"
    Shortcut {
        enabled: root.visible && !autocompletePopup.visible
        sequence: root.clearOutputShortcut
        onActivated: ApplicationModels.rpcConsoleModel.clear()
    }

    Shortcut {
        enabled: root.visible
        sequence: Qt.platform.os === "osx" ? "Meta+Shift+C" : "Ctrl+Shift+C"
        onActivated: outputView.copyAll()
    }

    // Exposed for E2E output-content verification.
    property int outputCount: ApplicationModels.rpcConsoleModel.outputModel.count

    // Exposed for E2E execution-complete detection.
    property bool executing: ApplicationModels.rpcConsoleModel.executing

    // Guard flag: true while Up/Down navigation is setting inputField.text
    // programmatically, so onTextChanged does not reset the history cursor.
    // Kept in a QtObject to avoid leaking this internal flag into the public API.
    QtObject {
        id: internal
        property bool navigatingHistory: false
    }

    property bool showHeader: true

    // The default wallet has an empty name. Endpoint kind is a separate fact.
    property string walletName: ""
    property bool walletContext: false
    property bool targetAvailable: true

    // Facts of the entry under the pointer or the context menu, looked up by
    // command id and category so front-trimming before the display snapshot
    // updates cannot resolve another entry's command.
    function entryFacts(row) {
        const info = outputView.rowInfo(row)
        if (info.entryFirst === undefined) return ({})
        const first = outputView.rowInfo(info.entryFirst)
        const commandId = first.group !== undefined ? Number(first.group) : 0
        const category = first.category !== undefined ? Number(first.category) : -1
        const facts = commandId > 0
            ? ApplicationModels.rpcConsoleModel.outputModel.entryForCommand(commandId, category)
            : ({})
        facts.entryFirst = info.entryFirst
        facts.entryLast = info.entryLast
        return facts
    }
    // A request can run again only as it was sent: not redacted, and on the
    // console's current target (#1131), which must be available.
    function canRunAgain(facts) {
        return facts.command !== undefined && facts.command.length > 0 && !facts.redacted
            && root.targetAvailable && !root.executing
            && facts.walletContext === root.walletContext && facts.walletName === root.walletName
    }
    function runAgain(facts) {
        if (!root.canRunAgain(facts)) return false
        return ApplicationModels.rpcConsoleModel.submitInput(facts.command, root.walletContext, root.walletName, root.targetAvailable)
    }
    function copyEntry(facts) {
        if (facts.entryFirst === undefined) return
        outputView.selectRows(facts.entryFirst, facts.entryLast)
        outputView.copySelection()
    }
    readonly property var hoveredFacts: outputView.hoverFirst >= 0 ? root.entryFacts(outputView.hoverFirst) : ({})
    property var menuFacts: ({})

    header: NavigationBar2 {
        visible: root.showHeader
        showBackButton: true
        backButtonObjectName: "consoleBackButton"
        onBackClicked: root.back()
        title: qsTr("Console")
        TapHandler {
            grabPermissions: PointerHandler.TakeOverForbidden
            onTapped: inputField.focus = false
        }
    }

    // Output uses virtualized, bounded text chunks. Search also includes rows
    // without instantiated delegates; each visible chunk supports select/copy.
    MonospaceOutputView {
        id: outputView
        objectName: "consoleOutputArea"
        // Commands and results stay in English, so they read left to right.
        LayoutMirroring.enabled: false
        LayoutMirroring.childrenInherit: true
        anchors {
            top: parent.top
            left: parent.left
            right: parent.right
            bottom: inputArea.top
            bottomMargin: 4
        }

        header: Component {
            Text {
                text: root.targetAvailable ? ApplicationModels.rpcConsoleModel.completionError : qsTr("The selected wallet is not ready for RPC commands.")
                visible: text.length > 0
                height: visible ? implicitHeight : 0
                color: Theme.color.dangerText
                wrapMode: Text.Wrap
                font.pixelSize: root.outputFontPixelSize
            }
        }
        listModel: ApplicationModels.rpcConsoleModel.outputModel
        contentRole: "content"
        contentTextFormat: Text.RichText
        leftColumnRole: "timestamp"
        leftColumnSample: "00:00:00"
        rightColumnRole: ""
        categoryRole: "category"
        fontPixelSize: root.outputFontPixelSize
        textLineHeight: Math.round(root.outputFontPixelSize * 1.4)
        contentColor: Theme.color.neutral9
        leftColumnColor: root.consoleTimeColor
        requestContentColor: root.consoleRequestColor
        replyContentColor: root.consoleReplyColor
        errorContentColor: Theme.color.dangerText
        requestLeftColumnColor: root.consoleRequestColor
        replyLeftColumnColor: root.consoleTimeColor
        errorLeftColumnColor: root.consoleTimeColor
        accessibleName: qsTr("Console output")
        autoScrollToBottom: true
        searchText: root.searchText
        horizontalPadding: 16
        topPadding: 16
        bottomPadding: 16
        rowSpacing: 5
        columnSpacing: 20
        leftColumnWidth: 60
        groupRole: "commandId"
        holdHover: entryActionsHover.hovered
        onContextMenuRequested: (row, x, y) => {
            root.menuFacts = row >= 0 ? root.entryFacts(row) : ({})
            const point = outputView.mapToItem(root, x, y)
            outputMenu.x = point.x
            outputMenu.y = point.y
            outputMenu.open()
        }
    }

    // Floating actions for the hovered entry, at the top right of its first row.
    Row {
        id: entryActions
        objectName: "consoleEntryActions"
        LayoutMirroring.enabled: false
        visible: root.tabActive && outputView.hoverFirst >= 0 && entryTop >= outputView.y
        readonly property real entryTop: { outputView.contentY; return outputView.y + outputView.rowTop(outputView.hoverFirst) }
        x: outputView.x + outputView.width - width - 24
        y: entryTop
        z: 2
        spacing: Theme.space.xs
        HoverHandler { id: entryActionsHover }
        IconButton {
            id: copyEntryButton
            objectName: "consoleCopyEntryButton"
            accessibleName: qsTr("Copy")
            iconSource: "qrc:/icons/copy.svg"
            size: 26
            iconSize: 16
            onClicked: root.copyEntry(root.hoveredFacts)
            HoverToolTip {
                objectName: "consoleCopyEntryTooltip"
                y: copyEntryButton.height + Theme.space.m
                visible: copyEntryButton.hovered
                text: copyEntryButton.accessibleName
            }
        }
        IconButton {
            id: runAgainButton
            objectName: "consoleRunAgainButton"
            visible: root.hoveredFacts.command !== undefined && root.hoveredFacts.command.length > 0
            enabled: root.canRunAgain(root.hoveredFacts)
            accessibleName: qsTr("Run again")
            iconSource: "image://images/refresh"
            size: 26
            iconSize: 16
            onClicked: root.runAgain(root.hoveredFacts)
            HoverToolTip {
                objectName: "consoleRunAgainTooltip"
                y: runAgainButton.height + Theme.space.m
                visible: runAgainButton.hovered
                text: runAgainButton.accessibleName
            }
        }
    }

    ContextMenu {
        id: outputMenu
        objectName: "consoleOutputMenu"
        ContextMenuButton {
            objectName: "consoleMenuCopy"
            text: qsTr("Copy")
            iconSource: "qrc:/icons/copy.svg"
            enabled: outputView.hasSelection
            onTriggered: outputView.copySelection()
        }
        ContextMenuButton {
            objectName: "consoleMenuCopyEntry"
            text: qsTr("Copy entry")
            enabled: root.menuFacts.entryFirst !== undefined
            onTriggered: root.copyEntry(root.menuFacts)
        }
        ContextMenuButton {
            objectName: "consoleMenuRunAgain"
            text: qsTr("Run again")
            visible: root.menuFacts.command !== undefined && root.menuFacts.command.length > 0
            enabled: root.canRunAgain(root.menuFacts)
            onTriggered: root.runAgain(root.menuFacts)
        }
        ContextMenuButton {
            objectName: "consoleMenuSelectAll"
            text: qsTr("Select all")
            enabled: outputView.count > 0
            onTriggered: outputView.selectRows(0, outputView.count - 1)
        }
    }

    // Autocomplete menu, aligned to the command field's left edge and styled
    // like the shared application context menus.
    ContextMenu {
        id: autocompletePopup
        objectName: "consoleAutocompletePopup"
        parent: inputArea
        x: inputContent.x + inputField.x
        y: -height - 4
        z: 10
        width: Math.min(inputField.width, 360)
        height: Math.min(autocompleteList.contentHeight + 2 * menuPadding, 228)
        minMenuWidth: 0
        backgroundColor: Theme.color.surface2
        focus: false
        // Modeless: the user keeps typing in the field while it is open.
        modal: false
        margins: 6
        // Deliberately NOT CloseOnPressOutside: a real mouse press on the submit
        // button would otherwise close this popup (and clear filteredCommands)
        // before the button's onClicked fires, so the button could never act on
        // the highlighted suggestion. Dismissal on outside taps is handled by the
        // input losing focus (see the TapHandler and inputField.onActiveFocusChanged).
        closePolicy: Popup.CloseOnEscape
        onClosed: if (root.filteredCommands.length > 0) root.completionDismissed = true

        // Qt's CloseOnEscape popup blocks WindowShortcuts outside its content,
        // even with focus:false. Keep this one action inside the active menu;
        // the mutually exclusive outer shortcut owns the ordinary view case.
        Shortcut {
            enabled: root.visible && autocompletePopup.visible
            sequence: root.clearOutputShortcut
            onActivated: ApplicationModels.rpcConsoleModel.clear()
        }

        ListView {
            id: autocompleteList
            objectName: "consoleAutocompleteList"
            // Popup content follows the window, not the left-to-right input row.
            LayoutMirroring.enabled: false
            LayoutMirroring.childrenInherit: true
            Layout.preferredWidth: autocompletePopup.width - 2 * autocompletePopup.menuPadding
            Layout.preferredHeight: Math.min(contentHeight, 216)
            clip: true
            currentIndex: root.autocompleteIndex
            highlightFollowsCurrentItem: true
            model: root.filteredCommands
            delegate: ContextMenuButton {
                required property string modelData
                required property int index
                objectName: "consoleAutocomplete_" + index
                width: autocompleteList.width
                text: modelData
                autoClose: false
                selected: root.completionSelected && index === root.autocompleteIndex
                focusPolicy: Qt.NoFocus
                // Apply the suggestion without stealing focus from the
                // input field — per MarnixCroes PR #540 feedback.
                onTriggered: root.applySuggestion(modelData)
            }
        }
    }

    // Apply an autocomplete suggestion without disturbing the input field's
    // focus / selection state.
    function applySuggestion(cmd) {
        inputField.text = cmd + " "
        inputField.cursorPosition = inputField.text.length
        completionDismissed = true
        autocompletePopup.close()
        inputField.forceActiveFocus()
    }

    // Command input area
    Rectangle {
        id: inputArea
        objectName: "consoleInputRow"
        LayoutMirroring.enabled: false
        LayoutMirroring.childrenInherit: true
        anchors {
            left: parent.left
            right: parent.right
            bottom: parent.bottom
        }
        height: 64
        color: Theme.color.surface1
        radius: Theme.radius.card

        Separator {
            id: inputDivider
            objectName: "consoleInputDivider"
            anchors {
                top: parent.top
                left: parent.left
                right: parent.right
            }
        }

        RowLayout {
            id: inputContent
            objectName: "consoleInputContent"
            anchors {
                fill: parent
                leftMargin: 12
                rightMargin: 12
                topMargin: 12
                bottomMargin: 12
            }
            spacing: 8

            Icon {
                objectName: "consolePromptIcon"
                source: "image://images/caret-right"
                color: Theme.color.accent
                size: 16
                Layout.preferredWidth: 16
                Layout.preferredHeight: 16
                Layout.alignment: Qt.AlignVCenter
            }

            TextField {
                id: inputField
                objectName: "consoleInput"
                Layout.fillWidth: true
                Layout.fillHeight: true
                // Use proportional text for translated placeholders so scripts such as Arabic
                // shape cleanly; switch to monospace once a command is typed.
                font: text.length === 0 ? Theme.text.caption.font : Theme.text.monoCaption.font
                color: Theme.color.neutral9
                placeholderText: qsTr("Enter command…")
                placeholderTextColor: Theme.color.placeholder
                leftPadding: 12
                rightPadding: 12
                topPadding: 0
                bottomPadding: 0
                // The translated placeholder follows the page; typed commands read left to right.
                horizontalAlignment: text.length === 0 && root.LayoutMirroring.enabled
                    ? TextInput.AlignRight : TextInput.AlignLeft
                verticalAlignment: TextInput.AlignVCenter
                background: Rectangle {
                    color: Theme.color.surface2
                    radius: Theme.radius.field

                    FieldBorderRings {
                        objectName: "consoleInputFocusRing"
                        anchors.fill: parent
                        visible: inputField.activeFocus
                        cornerRadius: parent.radius
                    }
                }

                maximumLength: 65536
                // Only keyboard navigation selects a completion for Enter.
                // Hover changes its appearance; Tab/click explicitly fill input.
                Keys.onReturnPressed: (event) => root.acceptHighlightedOrSubmit(event)
                Keys.onEnterPressed: (event) => root.acceptHighlightedOrSubmit(event)

                // Up/Down: navigate autocomplete when popup is open,
                // otherwise browse command history.
                Keys.onUpPressed: {
                    if (autocompletePopup.visible && root.filteredCommands.length > 0) {
                        root.autocompleteIndex = root.completionSelected ? Math.max(0, root.autocompleteIndex - 1) : 0
                        root.completionSelected = true
                    } else {
                        internal.navigatingHistory = true
                        var result = ApplicationModels.rpcConsoleModel.browseHistory(1, inputField.text)
                        inputField.text = result
                        inputField.cursorPosition = result.length
                        internal.navigatingHistory = false
                    }
                }
                Keys.onDownPressed: {
                    if (autocompletePopup.visible && root.filteredCommands.length > 0) {
                        root.autocompleteIndex = root.completionSelected ? Math.min(root.filteredCommands.length - 1, root.autocompleteIndex + 1) : 0
                        root.completionSelected = true
                    } else {
                        internal.navigatingHistory = true
                        var result = ApplicationModels.rpcConsoleModel.browseHistory(-1, inputField.text)
                        inputField.text = result
                        inputField.cursorPosition = result.length
                        internal.navigatingHistory = false
                    }
                }

                // Autocomplete keeps focus in the draft. Popup.CloseOnEscape
                // only handles Escape with popup focus, so route this local
                // UI edits from the focused field as well.
                Keys.onEscapePressed: (event) => {
                    if (autocompletePopup.visible)
                        autocompletePopup.close()
                    else
                        event.accepted = false
                }

                // Tab key: accept the top autocomplete suggestion.
                Keys.onTabPressed: (event) => {
                    if (autocompletePopup.visible && root.filteredCommands.length > 0) {
                        root.applySuggestion(root.filteredCommands[root.autocompleteIndex])
                        event.accepted = true
                    }
                }

                onTextChanged: {
                    root.commandDraft = inputField.text
                    if (!internal.navigatingHistory) {
                        ApplicationModels.rpcConsoleModel.resetHistoryNavigation()
                    }
                    root.completionDismissed = internal.navigatingHistory
                }

                // Auto-select existing text when the field gains focus
                // (MarnixCroes PR #540 feedback). Close the popup on blur.
                onActiveFocusChanged: {
                    if (activeFocus) {
                        selectAll()
                    } else {
                        autocompletePopup.close()
                    }
                }
            }
        }
    }

    // Matching is owned by the background model. The view owns dismissal and
    // keyboard selection; no full command-wallet list scan happens in JavaScript.
    property bool completionDismissed: false
    readonly property var filteredCommands: completionDismissed || ApplicationModels.rpcConsoleModel.completionBusy
        ? [] : ApplicationModels.rpcConsoleModel.completionSuggestions
    property int autocompleteIndex: 0
    property bool completionSelected: false
    Binding {
        target: ApplicationModels.rpcConsoleModel
        property: "completionPrefix"
        value: root.completionDismissed ? "" : inputField.text
    }
    onFilteredCommandsChanged: {
        autocompleteIndex = 0
        completionSelected = false
        if (filteredCommands.length > 0 && !internal.navigatingHistory && tabActive && inputField.activeFocus)
            autocompletePopup.open()
        else autocompletePopup.close()
    }

    // Unfocus inputField when the user taps anywhere outside it.
    // TakeOverForbidden gives a passive grab on every tap in the page —
    // interactive children (TextField, Button, TextEdit, Flickable) keep their
    // exclusive grabs and work normally; we just observe and react.
    TapHandler {
        grabPermissions: PointerHandler.TakeOverForbidden
        onTapped: {
            if (inputField.contains(inputField.mapFromItem(root, point.position.x, point.position.y)))
                return
            // Keep focus when tapping any control in the console input bar.
            if (inputArea.contains(inputArea.mapFromItem(root, point.position.x, point.position.y)))
                return
            inputField.focus = false
        }
    }

    function changeOutputFontSize(delta) {
        root.outputFontPixelSize = Math.max(root.minimumOutputFontPixelSize,
                                            Math.min(root.maximumOutputFontPixelSize,
                                                     root.outputFontPixelSize + delta))
    }

    function clearInputOrOutput() {
        if (inputField.text.length > 0) {
            inputField.text = ""
            inputField.forceActiveFocus()
            return
        }
        ApplicationModels.rpcConsoleModel.clear()
        inputField.forceActiveFocus()
    }

    // Resolve an explicit keyboard selection without changing the draft before
    // start. A busy/refused Enter preserves exactly what the user typed.
    function runHighlightedOrSubmit() {
        const command = autocompletePopup.visible && completionSelected && filteredCommands.length > 0
            ? filteredCommands[root.autocompleteIndex] : inputField.text
        submitCommand(command)
    }

    function acceptHighlightedOrSubmit(event) {
        runHighlightedOrSubmit()
        event.accepted = true
    }

    function submitCommand(cmd = inputField.text) {
        if (cmd.length === 0) return
        // Only clear the input if the command was accepted. submitCommand()
        // returns false when another command is still executing, so a refused
        // command stays in the field instead of silently vanishing.
        const accepted = ApplicationModels.rpcConsoleModel.submitInput(cmd, root.walletContext,
                                                                       root.walletName, root.targetAvailable)
        if (accepted) {
            inputField.text = ""
            completionDismissed = true
        }
    }
}
