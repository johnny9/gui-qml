// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Window 2.15
import QtTest 1.2
import "../../qml/controls"

TestCase {
    name: "ToastBanner"
    when: windowShown

    Window {
        id: testWindow
        width: 400
        height: 200
        visible: true
    }

    Component {
        id: bannerComponent
        ToastBanner {
            objectName: "toast"
            width: 360
            shown: false
            text: "Incorrect password"
        }
    }

    function cleanup() {
        Theme.motion.resetMode()
    }

    function test_disabled_action_does_not_trigger() {
        const banner = createTemporaryObject(bannerComponent, testWindow.contentItem, { shown: true, actionText: "Open", actionEnabled: false })
        let triggered = 0
        banner.actionTriggered.connect(function() { ++triggered })
        const action = findChild(banner, "toastActionButton")
        verify(action !== null)
        tryCompare(banner, "opacity", 1)
        compare(action.enabled, false)
        mouseClick(action)
        compare(triggered, 0)
        banner.actionEnabled = true
        mouseClick(action)
        compare(triggered, 1)
    }

    function test_reshown_while_fading_out_fades_back_in() {
        Theme.motion.mode = "full"
        const banner = createTemporaryObject(bannerComponent, testWindow.contentItem)
        banner.shown = true
        tryCompare(banner, "opacity", 1)

        banner.shown = false
        verify(banner.visible)
        verify(banner.opacity > 0.5)
        banner.shown = true
        verify(banner.opacity > 0.5)
        tryCompare(banner, "opacity", 1)
        wait(Theme.motion.fast * 2)
        compare(banner.opacity, 1)
        compare(banner.visible, true)
    }
}
