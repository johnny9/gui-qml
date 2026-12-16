// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Layouts 1.15
import QtTest 1.2
import "../../qml/controls"

TestCase {

    name: "ContextMenuPicker"
    when: windowShown
    width: 400
    height: 400

    Item {
        id: host
        width: parent.width
        height: parent.height
    }

    Component {
        id: objectsPickerComponent

        ColumnLayout {
            id: hostLayout
            width: 280
            height: implicitHeight
            property alias picker: _picker
            property string selectedValue: "date"
            property var activatedValue: null
            property int activatedCount: 0

            ContextMenuPicker {
                id: _picker
                title: "Sorting"
                currentValue: hostLayout.selectedValue
                selectionIconSource: "qrc:/icons/check"
                model: [
                    { text: "Date", value: "date" },
                    { text: "Amount", value: "amount" },
                    { text: "Address", value: "address" }
                ]
                onActivated: function(value) {
                    hostLayout.activatedValue = value
                    hostLayout.activatedCount += 1
                }
            }
        }
    }

    Component {
        id: primitivesPickerComponent

        ColumnLayout {
            width: 280
            height: implicitHeight
            property alias picker: _picker
            property var activatedValue: null

            ContextMenuPicker {
                id: _picker
                selectionIconSource: "qrc:/icons/check"
                model: ["All", "Sent", "Received"]
                onActivated: function(value) {
                    parent.activatedValue = value
                }
            }
        }
    }

    Component {
        id: noTitlePickerComponent

        ColumnLayout {
            width: 280
            height: implicitHeight
            property alias picker: _picker

            ContextMenuPicker {
                id: _picker
                selectionIconSource: "qrc:/icons/check"
                model: [{ text: "A", value: 1 }, { text: "B", value: 2 }]
            }
        }
    }

    Component {
        id: subtitlePickerComponent

        ColumnLayout {
            width: 280
            height: implicitHeight
            property alias picker: _picker

            ContextMenuPicker {
                id: _picker
                selectionIconSource: "qrc:/icons/check"
                subtitleRole: "subtitle"
                model: [
                    { text: "With subtitle", value: 1, subtitle: "Higher fees · Backward compatible" },
                    { text: "Warnings and errors", value: 2, subtitle: "" }
                ]
            }
        }
    }

    Component {
        id: longSubtitleMenuComponent

        ContextMenu {
            id: menu
            property alias picker: _picker

            ContextMenuPicker {
                id: _picker
                selectionIconSource: "qrc:/icons/check"
                subtitleRole: "subtitle"
                subtitleObjectNameRole: "subtitleObjectName"
                model: [
                    {
                        text: "Default",
                        value: 0,
                        subtitle: "A larger status bar with space for extra block and sync details",
                        subtitleObjectName: "longSubtitleRow0"
                    },
                    {
                        text: "Compact",
                        value: 1,
                        subtitle: "Standard height with core block details",
                        subtitleObjectName: "longSubtitleRow1"
                    }
                ]
            }
        }
    }

    function waitForRows(picker, count) {
        tryVerify(function() {
            return picker.itemAtIndex(count - 1) !== null
        })
    }

    function test_renders_object_model_rows() {
        const host_layout = createTemporaryObject(objectsPickerComponent, host)
        verify(host_layout !== null)
        const picker = host_layout.picker
        waitForRows(picker, 3)

        compare(picker.itemAtIndex(0).rowText, "Date")
        compare(picker.itemAtIndex(0).rowValue, "date")
    }

    function test_section_title_uses_bold_caption_typography() {
        const host_layout = createTemporaryObject(objectsPickerComponent, host)
        verify(host_layout !== null)
        const picker = host_layout.picker
        compare(picker.titleItem.font.pixelSize, Theme.text.captionStrong.pixelSize)
        compare(picker.titleItem.font.weight, Font.DemiBold)
        compare(picker.titleItem.lineHeight, Theme.text.captionStrong.lineHeight)
    }

    function test_activating_row_emits_without_replacing_currentValue_binding() {
        const host_layout = createTemporaryObject(objectsPickerComponent, host)
        verify(host_layout !== null)
        const picker = host_layout.picker
        waitForRows(picker, 3)

        picker.itemAtIndex(1).forceActiveFocus()
        verify(picker.itemAtIndex(1).activeFocus)
        keyClick(Qt.Key_Space)
        compare(picker.currentValue, "date")
        compare(host_layout.activatedValue, "amount")
        compare(host_layout.activatedCount, 1)

        host_layout.selectedValue = "address"
        compare(picker.currentValue, "address")
        compare(picker.itemAtIndex(2).selected, true)
    }

    function test_programmatic_change_updates_selection_without_activated() {
        const host_layout = createTemporaryObject(objectsPickerComponent, host)
        verify(host_layout !== null)
        const picker = host_layout.picker
        waitForRows(picker, 3)

        host_layout.selectedValue = "address"
        compare(picker.itemAtIndex(2).selected, true)
        compare(picker.itemAtIndex(0).selected, false)
        compare(host_layout.activatedCount, 0)
    }

    function test_unmatched_currentvalue_renders_zero_selected() {
        const host_layout = createTemporaryObject(objectsPickerComponent, host)
        verify(host_layout !== null)
        const picker = host_layout.picker
        waitForRows(picker, 3)

        host_layout.selectedValue = "doesnotexist"
        for (let i = 0; i < 3; ++i) {
            compare(picker.itemAtIndex(i).selected, false)
        }
    }

    function test_primitives_model_works() {
        const host_layout = createTemporaryObject(primitivesPickerComponent, host)
        verify(host_layout !== null)
        const picker = host_layout.picker
        waitForRows(picker, 3)

        compare(picker.itemAtIndex(0).rowText, "All")
        compare(picker.itemAtIndex(0).rowValue, "All")
        picker.itemAtIndex(2).forceActiveFocus()
        verify(picker.itemAtIndex(2).activeFocus)
        keyClick(Qt.Key_Space)
        compare(host_layout.activatedValue, "Received")
    }

    function test_empty_title_omits_header() {
        const host_layout = createTemporaryObject(noTitlePickerComponent, host)
        verify(host_layout !== null)
        const picker = host_layout.picker
        waitForRows(picker, 2)

        compare(picker.implicitHeight, 2 * picker.rowHeight)
    }

    function test_row_height_depends_on_actual_subtitle_content() {
        const host_layout = createTemporaryObject(subtitlePickerComponent, host)
        verify(host_layout !== null)
        const picker = host_layout.picker
        waitForRows(picker, 2)

        compare(picker.itemAtIndex(0).implicitHeight, picker.subtitleRowHeight)
        compare(picker.itemAtIndex(1).implicitHeight, picker.rowHeight)
    }

    function test_width_and_row_heights_scale_with_text_scale() {
        const host_layout = createTemporaryObject(subtitlePickerComponent, host)
        verify(host_layout !== null)
        const picker = host_layout.picker
        waitForRows(picker, 2)

        const savedScale = Theme.textScale
        try {
            Theme.textScale = 1.0
            const baseWidth = picker.rowsWidth
            const baseRowHeight = picker.rowHeight
            const baseSubtitleRowHeight = picker.subtitleRowHeight
            verify(baseWidth > 0)
            verify(picker.implicitWidth >= baseWidth)

            Theme.textScale = 1.3
            tryVerify(function() { return picker.rowsWidth > baseWidth })
            verify(picker.rowsWidth <= picker.maximumRowWidth)
            verify(picker.implicitWidth >= picker.rowsWidth)
            verify(picker.rowHeight >= baseRowHeight)
            verify(picker.rowHeight >= Theme.text.menuItem.lineHeight + Theme.space.m)
            verify(picker.subtitleRowHeight > baseSubtitleRowHeight)
            verify(picker.subtitleRowHeight >= Theme.text.menuItem.lineHeight + Theme.space.xxs + Theme.text.caption.lineHeight + Theme.space.m)
        } finally {
            Theme.textScale = savedScale
        }
    }

    function test_long_subtitle_wraps_and_grows_row_without_overlap() {
        const savedScale = Theme.textScale
        const menu = createTemporaryObject(longSubtitleMenuComponent, host)
        verify(menu !== null)
        const picker = menu.picker
        waitForRows(picker, 2)
        try {
            Theme.textScale = 1.3
            menu.open()
            tryCompare(menu, "opened", true)
            verify(waitForRendering(menu.contentItem))

            const row0 = picker.itemAtIndex(0)
            const row1 = picker.itemAtIndex(1)
            const subtitle0 = findChild(row0, "longSubtitleRow0")
            verify(row0 !== null && row1 !== null && subtitle0 !== null)

            tryVerify(function() { return subtitle0.lineCount > 1 }, 5000, "long subtitle must wrap at 130% text scale")
            compare(subtitle0.truncated, false)
            verify(row0.height > picker.subtitleRowHeight)
            verify(row0.y + row0.height <= row1.y + 0.5,
                "wrapped row0 bottom " + (row0.y + row0.height) + " overlapped row1 top " + row1.y)
            const subtitleBottom = subtitle0.mapToItem(row0, 0, subtitle0.contentHeight).y
            verify(subtitleBottom <= row0.height,
                "subtitle bottom " + subtitleBottom + " exceeded row0 height " + row0.height)
            verify(picker.implicitHeight >= row0.height + row1.height)
        } finally {
            menu.close()
            Theme.textScale = savedScale
        }
    }
}
