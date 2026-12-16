// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Layouts 1.15

Item {
    id: rowRoot
    signal matchPositionReady(real top, real bottom)
    // Selection across rows comes from the view's model, in plain-text positions.
    required property int viewSelectionStartRow
    required property int viewSelectionStartPosition
    required property int viewSelectionEndRow
    required property int viewSelectionEndPosition
    // The hovered entry, as display rows.
    required property int viewHoverFirst
    required property int viewHoverLast
    required property color viewHoverColor
    required property int entryFirst
    required property int entryLast
    readonly property bool hoveredEntry: rowRoot.viewHoverFirst >= 0 && rowRoot.index >= rowRoot.viewHoverFirst && rowRoot.index <= rowRoot.viewHoverLast
    readonly property bool selectedRow: rowRoot.viewSelectionStartRow >= 0 && rowRoot.index >= rowRoot.viewSelectionStartRow && rowRoot.index <= rowRoot.viewSelectionEndRow
    // The columns are top-aligned, so the row is as tall as its tallest
    // column. Reading the RowLayout's implicitHeight here instead makes Qt 6.2
    // report a binding loop while the layout resizes the wrapping content.
    implicitHeight: Math.max(leftColumn.visible ? leftColumn.implicitHeight : 0, contentTextEditor.implicitHeight,
                             rightColumn.visible ? rightColumn.implicitHeight : 0)
    required property real viewHorizontalPadding
    required property string viewCategoryRole
    required property int viewColumnSpacing
    required property color viewContentColor
    required property string viewContentRole
    required property int viewContentTextFormat
    required property int viewErrorCategory
    required property color viewErrorContentColor
    required property color viewErrorLeftColumnColor
    required property string viewFontFamily
    required property int viewFontPixelSize
    required property int viewFontWeight
    required property color viewLeftColumnColor
    required property string viewLeftColumnRole
    required property int viewLeftColumnWidth
    required property string viewObjectName
    required property int viewReplyCategory
    required property color viewReplyContentColor
    required property color viewReplyLeftColumnColor
    required property int viewRequestCategory
    required property color viewRequestContentColor
    required property color viewRequestLeftColumnColor
    required property color viewRightColumnColor
    required property string viewRightColumnRole
    required property int viewRightColumnWidth
    required property string viewSearchText
    required property color viewSelectedTextColor
    required property color viewSelectionColor
    required property int viewTextLineHeight
    required property real measuredLeftWidth
    required property real measuredRightWidth

    required property string content
    required property string plainContent
    required property string leftText
    required property string rightText
    required property int category
    required property int index
    required property int viewSearchRow
    required property int viewSearchStart
    required property int viewSearchEnd
    readonly property string rowContent: content
    readonly property int rowCategory: category
    function scheduleSearchSelection() { selectionTimer.restart() }
    function applySearchSelection() {
        // The current search match wins over the drag selection on its row.
        if (index !== viewSearchRow || viewSearchStart < 0) {
            if (!selectedRow) { contentTextEditor.deselect(); return }
            contentTextEditor.select(index === viewSelectionStartRow ? viewSelectionStartPosition : 0,
                                     index === viewSelectionEndRow ? viewSelectionEndPosition : contentTextEditor.length)
            return
        }
        contentTextEditor.select(viewSearchStart, viewSearchEnd)
        const startRect = contentTextEditor.positionToRectangle(viewSearchStart)
        const endRect = contentTextEditor.positionToRectangle(Math.max(viewSearchStart, viewSearchEnd - 1))
        matchPositionReady(y + contentTextEditor.y + startRect.y,
                           y + contentTextEditor.y + endRect.y + endRect.height)
    }
    onViewSearchRowChanged: scheduleSearchSelection()
    onViewSearchStartChanged: scheduleSearchSelection()
    onViewSearchEndChanged: scheduleSearchSelection()
    onIndexChanged: scheduleSearchSelection()
    onViewSelectionStartRowChanged: scheduleSearchSelection()
    onViewSelectionStartPositionChanged: scheduleSearchSelection()
    onViewSelectionEndRowChanged: scheduleSearchSelection()
    onViewSelectionEndPositionChanged: scheduleSearchSelection()
    Component.onCompleted: scheduleSearchSelection()
    ListView.onReused: scheduleSearchSelection()
    Timer { id: selectionTimer; interval: 0; repeat: false; onTriggered: rowRoot.applySearchSelection() }
    readonly property bool useCategoryColors: rowRoot.viewCategoryRole !== ""
    readonly property color effectiveContentColor: !useCategoryColors
                                                  ? rowRoot.viewContentColor
                                                  : rowCategory === rowRoot.viewRequestCategory
                                                    ? rowRoot.viewRequestContentColor
                                                    : rowCategory === rowRoot.viewErrorCategory
                                                      ? rowRoot.viewErrorContentColor
                                                      : rowCategory === rowRoot.viewReplyCategory
                                                        ? rowRoot.viewReplyContentColor
                                                        : rowRoot.viewContentColor
    readonly property color effectiveLeftColumnColor: !useCategoryColors
                                                    ? rowRoot.viewLeftColumnColor
                                                    : rowCategory === rowRoot.viewRequestCategory
                                                      ? rowRoot.viewRequestLeftColumnColor
                                                      : rowCategory === rowRoot.viewErrorCategory
                                                        ? rowRoot.viewErrorLeftColumnColor
                                                        : rowCategory === rowRoot.viewReplyCategory
                                                          ? rowRoot.viewReplyLeftColumnColor
                                                          : rowRoot.viewLeftColumnColor
    property alias contentEditor: contentTextEditor

    objectName: rowRoot.viewObjectName.length > 0 ? rowRoot.viewObjectName + "_row_" + index : ""

    Accessible.role: Accessible.ListItem
    Accessible.name: plainContent

    Rectangle {
        objectName: rowRoot.viewObjectName.length > 0 ? rowRoot.viewObjectName + "_hover_" + rowRoot.index : ""
        anchors.fill: parent
        anchors.topMargin: -1
        anchors.bottomMargin: -1
        visible: rowRoot.hoveredEntry
        color: rowRoot.viewHoverColor
    }

    RowLayout {
    id: rowLayout
    anchors.left: parent.left
    anchors.right: parent.right
    anchors.leftMargin: rowRoot.viewHorizontalPadding
    anchors.rightMargin: rowRoot.viewHorizontalPadding
    spacing: rowRoot.viewColumnSpacing

    // Left column (optional)
    Text {
        id: leftColumn
        objectName: rowRoot.viewObjectName.length > 0 ? rowRoot.viewObjectName + "_left_" + rowRoot.index : ""
        visible: rowRoot.viewLeftColumnRole !== ""
        text: rowRoot.leftText
        font.family: rowRoot.viewFontFamily
        font.weight: rowRoot.viewFontWeight
        font.pixelSize: rowRoot.viewFontPixelSize
        lineHeight: rowRoot.viewTextLineHeight > 0 ? rowRoot.viewTextLineHeight : 1.0
        lineHeightMode: rowRoot.viewTextLineHeight > 0 ? Text.FixedHeight : Text.ProportionalHeight
        color: rowRoot.effectiveLeftColumnColor
        Layout.minimumWidth: Math.ceil(Math.max(rowRoot.measuredLeftWidth, implicitWidth))
        Layout.preferredWidth: Math.max(rowRoot.viewLeftColumnWidth, Layout.minimumWidth)
        Layout.alignment: Qt.AlignTop
        wrapMode: Text.NoWrap
    }

    // Main content column: TextEdit for per-row select + copy.
    TextEdit {
        id: contentTextEditor
        objectName: rowRoot.viewObjectName.length > 0 ? rowRoot.viewObjectName + "_content_" + rowRoot.index : ""
        text: rowRoot.rowContent
        onTextChanged: rowRoot.scheduleSearchSelection()
        onWidthChanged: if (rowRoot.index === rowRoot.viewSearchRow) rowRoot.scheduleSearchSelection()
        readOnly: true
        // The view selects across rows; a row never starts its own selection.
        selectByMouse: false
        persistentSelection: true
        textFormat: rowRoot.viewContentTextFormat
        wrapMode: Text.WrapAnywhere
        font.family: rowRoot.viewFontFamily
        font.weight: rowRoot.viewFontWeight
        font.pixelSize: rowRoot.viewFontPixelSize
        color: rowRoot.effectiveContentColor
        selectionColor: rowRoot.viewSelectionColor
        selectedTextColor: rowRoot.viewSelectedTextColor
        activeFocusOnPress: true

        Layout.fillWidth: true
        Layout.alignment: Qt.AlignTop
    }

    // Right column (optional)
    Text {
        id: rightColumn
        objectName: rowRoot.viewObjectName.length > 0 ? rowRoot.viewObjectName + "_right_" + rowRoot.index : ""
        visible: rowRoot.viewRightColumnRole !== ""
        text: rowRoot.rightText
        font.family: rowRoot.viewFontFamily
        font.weight: rowRoot.viewFontWeight
        font.pixelSize: rowRoot.viewFontPixelSize
        lineHeight: rowRoot.viewTextLineHeight > 0 ? rowRoot.viewTextLineHeight : 1.0
        lineHeightMode: rowRoot.viewTextLineHeight > 0 ? Text.FixedHeight : Text.ProportionalHeight
        color: rowRoot.viewRightColumnColor
        Layout.preferredWidth: rowRoot.viewRightColumnWidth > 0 ? rowRoot.viewRightColumnWidth : rowRoot.measuredRightWidth
        Layout.alignment: Qt.AlignTop
        horizontalAlignment: Text.AlignRight
        wrapMode: Text.NoWrap
    }
}
}
