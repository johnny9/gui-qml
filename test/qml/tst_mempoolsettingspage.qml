// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtTest 1.2
import org.bitcoincore.qt 1.0
import "../../qml/pages/settings"

TestCase {
    name: "MempoolSettingsPage"
    when: windowShown
    visible: true
    width: 600
    height: 640

    Component {
        id: pageComponent

        MempoolSettingsPage {
            width: 560
            height: 600
        }
    }

    function init() {
        optionsModel.clearCoreSettingStatusesForTest()
        optionsModel.maxMempoolSizeMB = 300
        optionsModel.mempoolError = ""
        optionsModel.mempoolSettingsDirty = false
        nodeModel.shutdownRequested = false
        nodeModel.mempoolTransactionCount = 0
        nodeModel.mempoolUsageMB = 0
        nodeModel.mempoolMaxUsageMB = 300
        nodeModel.mempoolInfoPollingActive = false
    }

    function cleanup() {
        optionsModel.clearCoreSettingStatusesForTest()
        optionsModel.maxMempoolSizeMB = 300
        optionsModel.mempoolError = ""
        optionsModel.mempoolSettingsDirty = false
        nodeModel.shutdownRequested = false
        nodeModel.mempoolInfoPollingActive = false
    }

    function test_displays_mempool_stats_and_polling_lifecycle() {
        nodeModel.mempoolTransactionCount = 1234
        nodeModel.mempoolUsageMB = 12.5
        nodeModel.mempoolMaxUsageMB = 300

        const page = createTemporaryObject(pageComponent, this)
        verify(page !== null)
        compare(nodeModel.mempoolInfoPollingActive, true)

        const txRow = findChild(page, "mempoolTransactionsRow")
        const memRow = findChild(page, "mempoolMemoryUsedRow")
        verify(txRow !== null)
        verify(memRow !== null)
        verify(txRow.value.indexOf("1") !== -1)
        verify(memRow.value.indexOf("12.5") !== -1)
        verify(memRow.value.indexOf("300") !== -1)

        page.visible = false
        compare(nodeModel.mempoolInfoPollingActive, false)
        page.visible = true
        compare(nodeModel.mempoolInfoPollingActive, true)

        page.destroy()
        wait(0)
        compare(nodeModel.mempoolInfoPollingActive, false)
    }

    function test_size_limit_edits_validation_shutdown_guard_and_restart_banner() {
        const page = createTemporaryObject(pageComponent, this)
        verify(page !== null)

        const banner = findChild(page, "mempoolRestartNotice")
        const row = findChild(page, "mempoolSizeLimitRow")
        const input = findChild(page, "mempoolSizeLimitInput")
        verify(banner !== null)
        verify(row !== null)
        verify(input !== null)
        compare(banner.shown, false)
        compare(input.text, "300")

        // Valid edit submits through setMaxMempoolSizeText.
        input.text = "512"
        row.editingFinished()
        compare(optionsModel.maxMempoolSizeMB, 512)
        compare(row.errorText, "")

        // Invalid text displays errorText and hides supportingText.
        optionsModel.setCoreSettingStatusForTest("maxmempool", true, "bitcoin_conf", "From config", true)
        input.text = "abc"
        row.editingFinished()
        compare(row.errorText, "Enter a whole number.")
        compare(row.supportingText, "")

        // External model change resynchronizes the text field.
        optionsModel.mempoolError = ""
        optionsModel.maxMempoolSizeMB = 640
        compare(input.text, "640")
        compare(row.supportingText, "From config")

        // Restart banner tracks mempoolSettingsDirty.
        optionsModel.mempoolSettingsDirty = true
        compare(banner.shown, true)

        // Shutdown guard drops unconfirmed edits on focus loss.
        nodeModel.shutdownRequested = true
        input.text = "128"
        row.editingFinished()
        compare(optionsModel.maxMempoolSizeMB, 640)
    }

    function test_command_line_read_only_disables_input_and_shows_info() {
        const info = "Set by command line (-maxmempool)."
        optionsModel.setCoreSettingStatusForTest("maxmempool", false, "command_line", info, false)

        const page = createTemporaryObject(pageComponent, this)
        verify(page !== null)

        const row = findChild(page, "mempoolSizeLimitRow")
        verify(row !== null)
        compare(row.enabled, false)
        compare(row.supportingText, info)
    }
}
