// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Window 2.15
import QtTest 1.2
import org.bitcoincore.qt 1.0
import "../../qml/pages/node" as NodePages
import "../../qml/pages/settings" as SettingsPages

// Console output entry actions (#933): Run again respects the console's
// target, and a hover never survives rows shifting under it.
TestCase {
    id: testCase
    name: "CommandConsole"
    when: windowShown
    width: 800
    height: 600

    Window {
        id: testWindow
        width: 800
        height: 600
        visible: true
    }

    Component {
        id: consoleComponent
        NodePages.CommandConsole { width: 760; height: 560; tabActive: true }
    }

    Component {
        id: settingsConsoleComponent
        SettingsPages.SettingsRpcConsoleView { width: 475; height: 569 }
    }

    readonly property var output: ApplicationModels.rpcConsoleModel.outputModel

    function init() { output.clearForTest() }
    function cleanup() { output.clearForTest() }

    function createConsole(properties) {
        const console = createTemporaryObject(consoleComponent, testWindow.contentItem, properties || {})
        verify(console !== null)
        const view = findChild(console, "consoleOutputArea")
        verify(view !== null)
        return { console: console, view: view }
    }

    function test_run_again_requires_the_available_matching_target() {
        output.appendForTest("getblockcount", 0, 7, "getblockcount", false, false, "")
        output.appendForTest("101", 1, 7)
        // Even with a command, redaction alone must block running it again.
        output.appendForTest("walletpassphrase(…)", 0, 8, "walletpassphrase(…)", true, false, "")
        output.appendForTest("getbalance", 0, 9, "getbalance", false, true, "alice")
        const c = createConsole()
        tryCompare(c.view, "count", 4)
        const request = c.console.entryFacts(0)
        compare(request.command, "getblockcount")
        // A request and its reply are separate entries.
        compare(request.entryFirst, 0); compare(request.entryLast, 0)
        compare(c.console.entryFacts(1).entryFirst, 1)
        verify(c.console.canRunAgain(request))
        const before = ApplicationModels.rpcConsoleModel.commandCount
        c.console.runAgain(request)
        compare(ApplicationModels.rpcConsoleModel.commandCount, before + 1)
        compare(ApplicationModels.rpcConsoleModel.lastCommand, "getblockcount")

        // An unavailable target refuses, without submitting.
        c.console.targetAvailable = false
        verify(!c.console.canRunAgain(request))
        verify(!c.console.runAgain(request))
        compare(ApplicationModels.rpcConsoleModel.commandCount, before + 1)
        c.console.targetAvailable = true

        // A redacted request cannot run again, and replies offer nothing.
        verify(!c.console.canRunAgain(c.console.entryFacts(2)))
        verify(!c.console.canRunAgain(c.console.entryFacts(1)))

        // A wallet request runs only on the same wallet (#1131).
        const wallet = c.console.entryFacts(3)
        verify(!c.console.canRunAgain(wallet))
        c.console.walletContext = true
        c.console.walletName = "bob"
        verify(!c.console.canRunAgain(wallet))
        c.console.walletName = "alice"
        verify(c.console.canRunAgain(wallet))
    }

    function test_rows_shifting_clears_the_hover_even_over_its_actions() {
        output.appendForTest("old", 1, 1)
        output.appendForTest("getblockcount", 0, 2, "getblockcount")
        output.appendForTest("101", 1, 2)
        const c = createConsole()
        tryCompare(c.view, "count", 3)
        c.view.hoveredRow = 1
        compare(c.view.hoverFirst, 1)
        // The pointer is over the floating actions.
        c.view.holdHover = true
        output.removeFirstForTest(1)
        tryCompare(c.view, "count", 2)
        // The old row index now names other text; the hover must not reappear.
        compare(c.view.hoveredRow, -1)
        compare(c.view.hoverFirst, -1)
        const actions = findChild(c.console, "consoleEntryActions")
        compare(actions.visible, false)
        c.view.holdHover = false
        compare(c.view.hoveredRow, -1)
    }

    function test_output_menu_closes_when_leaving_the_tab() {
        output.appendForTest("getblockcount", 0, 3, "getblockcount")
        const c = createConsole()
        tryCompare(c.view, "count", 1)
        const menu = findChild(c.console, "consoleOutputMenu")
        menu.open()
        tryCompare(menu, "opened", true)
        c.console.tabActive = false
        tryCompare(menu, "visible", false)
    }

    function test_run_again_tracks_command_id_while_trimming_lags_display() {
        output.appendForTest("first", 0, 11, "first")
        output.appendForTest("second", 0, 12, "second")
        output.appendForTest("third", 0, 13, "third")
        const c = createConsole()
        tryCompare(c.view, "count", 3)

        // Trim the front row synchronously; MonospaceOutputModel updates
        // asynchronously, so the display snapshot still holds stale sourceRow
        // indices until the next turn.
        output.removeFirstForTest(1)
        compare(c.view.count, 3)

        // Display row 1 (command 12) must still resolve "second", not "third".
        const kept = c.console.entryFacts(1)
        compare(kept.command, "second")
        verify(c.console.canRunAgain(kept))
        const before = ApplicationModels.rpcConsoleModel.commandCount
        c.console.runAgain(kept)
        compare(ApplicationModels.rpcConsoleModel.commandCount, before + 1)
        compare(ApplicationModels.rpcConsoleModel.lastCommand, "second")

        // Display row 0 (trimmed command 11) must resolve empty instead of
        // picking up command 12's entry.
        const trimmed = c.console.entryFacts(0)
        verify(!c.console.canRunAgain(trimmed))
        verify(!c.console.runAgain(trimmed))
        compare(ApplicationModels.rpcConsoleModel.commandCount, before + 1)
    }

    function test_minimum_window_keeps_warning_banner_unclipped_when_input_focuses() {
        const page = createTemporaryObject(settingsConsoleComponent, testWindow.contentItem)
        verify(page !== null)
        verify(waitForRendering(page))
        const banner = findChild(page, "rpcConsoleWarningBanner")
        const input = findChild(page, "consoleInput")
        verify(banner !== null)
        verify(input !== null)
        input.forceActiveFocus()
        page.ensureFocusedItemVisible()
        compare(page.scrollArea.contentY, 0)
        const bannerTop = banner.mapToItem(page.scrollView, 0, 0).y
        verify(bannerTop >= 0)
    }
}
