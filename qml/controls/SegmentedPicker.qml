// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Controls 2.15
import org.bitcoincore.qt 1.0

TabBar {
    id: root

    property var model: []
    // Set by a hosting FormRow, whose label names the picker.
    property string rowTitle: ""
    property string rowDescription: ""
    // No selection (currentIndex -1) has no text.
    readonly property string currentText: currentIndex >= 0 && currentIndex < model.length ? optionText(model[currentIndex]) : ""

    signal selected(int index, var option)

    function moveSelection(index) {
        if (index < 0 || index >= root.model.length) return
        const segment = segments.itemAt(index)
        if (!segment || !segment.enabled) return
        segment.forceActiveFocus(Qt.TabFocusReason)
        root.selected(index, root.model[index])
    }

    function optionText(option) {
        if (typeof option === "object" && option !== null && option.text !== undefined) {
            return option.text
        }
        return option
    }

    property FontMetrics labelMetrics: FontMetrics { font: Theme.text.captionStrong.font }
    readonly property int minimumContentWidth: {
        // Subscribe to font and text-scale changes; advanceWidth() is a method call.
        if (labelMetrics.font.pixelSize < 0 || Theme.textScale <= 0 || !model || model.length === 0) return 0
        let widest = 0
        for (let i = 0; i < model.length; ++i) {
            const label = String(optionText(model[i]))
            const measured = Math.max(labelMetrics.advanceWidth(label), labelMetrics.boundingRect(label).width)
            widest = Math.max(widest, Math.ceil(measured) + Theme.space.m * 2 + Theme.space.xs)
        }
        return widest * model.length + spacing * (model.length - 1) + padding * 2
    }
    readonly property var segmentWidths: {
        // Subscribe to font and text-scale changes; advanceWidth() is a method call.
        if (labelMetrics.font.pixelSize < 0 || Theme.textScale <= 0 || !model || model.length === 0) return []
        const count = model.length
        const usable = Math.max(0, availableWidth - spacing * (count - 1))
        const equal = usable / count
        const minPad = Theme.space.xs * 2 + 2
        const needs = []
        let widest = 0
        let totalNeed = 0
        for (let i = 0; i < count; ++i) {
            const label = String(optionText(model[i]))
            const measured = Math.max(labelMetrics.advanceWidth(label), labelMetrics.boundingRect(label).width)
            const need = Math.ceil(measured) + minPad
            needs.push(need)
            widest = Math.max(widest, need)
            totalNeed += need
        }
        if (widest <= equal) {
            return needs.map(function() { return equal })
        }
        if (totalNeed <= usable) {
            const extra = (usable - totalNeed) / count
            return needs.map(function(need) { return need + extra })
        }
        return needs.map(function(need) { return usable * need / Math.max(1, totalNeed) })
    }

    implicitHeight: Math.max(Theme.size.control, Theme.text.captionStrong.lineHeight + 2 * root.padding + 6)
    implicitWidth: Math.max(360, minimumContentWidth)
    padding: 5
    spacing: 5
    Accessible.role: Accessible.PageTabList
    Accessible.name: rowTitle
    Accessible.description: rowDescription

    background: Rectangle {
        color: Theme.color.surface2
        radius: Theme.radius.m

        Behavior on color {
            enabled: Theme.motion.animated
            ColorAnimation { duration: Theme.motion.normal }
        }
    }

    // A view keeps changing options out of the Qt 6.4 layout engine.
    contentItem: ListView {
        model: root.contentModel
        currentIndex: root.currentIndex
        spacing: root.spacing
        orientation: ListView.Horizontal
        interactive: false
    }

    // Keying the Repeater by option count keeps delegates alive when model
    // labels re-evaluate (e.g. runtime language switches), preventing TabBar
    // from clearing and resetting currentIndex to 0.
    Repeater {
        id: segments
        model: root.model ? root.model.length : 0

        Segment {
            required property int index
            readonly property var optionData: root.model && index >= 0 && index < root.model.length
                ? root.model[index] : null

            objectName: typeof optionData === "object" && optionData !== null && optionData.objectName !== undefined
                ? optionData.objectName
                : (root.objectName.length > 0 ? root.objectName + "Option_" + index : "")
            width: index < root.segmentWidths.length ? root.segmentWidths[index] : 0
            height: root.availableHeight
            autoExclusive: true
            checked: index === root.currentIndex
            // An option can be {text, enabled: false}, such as a format a wallet can't offer.
            enabled: typeof optionData !== "object" || optionData === null || optionData.enabled !== false
            text: root.optionText(optionData)
            Accessible.role: Accessible.PageTab
            Keys.onLeftPressed: root.moveSelection(index + (root.mirrored ? 1 : -1))
            Keys.onRightPressed: root.moveSelection(index + (root.mirrored ? -1 : 1))

            onClicked: {
                root.selected(index, optionData)
            }
        }
    }

    // The selected segment is the one orange control in the app.
    component Segment: TabButton {
        id: segment

        checkable: true
        hoverEnabled: AppMode.isDesktop
        // Roving tab stop; a focused segment stays a stop until focus leaves it.
        focusPolicy: (segment.checked || segment.activeFocus) ? Qt.StrongFocus : Qt.ClickFocus
        leftPadding: Theme.space.xs
        rightPadding: Theme.space.xs
        topPadding: 5
        bottomPadding: 5

        contentItem: CoreText {
            text: segment.text
            textStyle: segment.checked ? Theme.text.captionStrong : Theme.text.caption
            wrap: false
            elide: Text.ElideRight
            color: !segment.enabled ? Theme.color.disabledContent
                : segment.checked ? Theme.color.accentForeground : Theme.color.neutral9

            Behavior on color {
                enabled: Theme.motion.animated
                ColorAnimation { duration: Theme.motion.normal }
            }
        }

        background: Rectangle {
            color: segment.checked ? Theme.color.accent
                : segment.hovered ? Theme.color.surface3
                : Theme.color.surface2
            radius: Theme.radius.s

            Behavior on color {
                enabled: Theme.motion.animated
                ColorAnimation { duration: Theme.motion.normal }
            }
        }

        FocusBorder {
            objectName: segment.objectName.length > 0 ? segment.objectName + "FocusBorder" : ""
            visible: segment.visualFocus
            targetRadius: Theme.radius.s
            z: 1
        }
    }
}
