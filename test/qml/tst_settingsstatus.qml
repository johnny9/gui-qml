// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtTest 1.2
import org.bitcoincore.qt 1.0
import "../../qml/pages/settings"

TestCase {
    name: "SettingsStatus"
    when: windowShown
    visible: true
    width: 520
    height: 720

    Component {
        id: connectionSettingsComponent

        ConnectionSettingsPage {
            settingsModel: optionsModel
            width: 460
            height: 680
        }
    }

    Component {
        id: displaySettingsComponent

        DisplaySettingsPage {
            width: 460
            height: 680
        }
    }

    Component {
        id: aboutSettingsComponent

        AboutSettingsPage {
            width: 460
            height: 680
        }
    }

    function init() {
        AppMode.walletEnabled = true
        optionsModel.connectionSettingsDirty = false
        optionsModel.proxySettingsDirty = false
        optionsModel.clearCoreSettingStatusesForTest()
    }

    function cleanup() {
        AppMode.walletEnabled = true
        optionsModel.connectionSettingsDirty = false
        optionsModel.proxySettingsDirty = false
    }

    function createConnectionSettingsPage() {
        const page = createTemporaryObject(connectionSettingsComponent, this)
        verify(page !== null)
        return page
    }

    function test_command_line_status_disables_setting_row() {
        const text = "Set by command line (-listen). Remove the command-line option to change this here."
        optionsModel.setCoreSettingStatusForTest("listen", false, "command_line", text, false)

        const page = createConnectionSettingsPage()
        const row = findChild(page, "listenSettingRow")
        const toggle = findChild(page, "listenSwitch")
        const info = findChild(page, "listenSettingRowSupportingText")
        verify(row !== null)
        verify(toggle !== null)
        verify(info !== null)
        verify(!row.enabled)
        verify(!toggle.enabled)
        compare(info.visible, true)
        compare(info.text, text)
    }

    function test_config_status_shows_gui_override_copy() {
        const text = "Loaded from bitcoin.conf. Changing this saves a GUI override in settings.json."
        optionsModel.setCoreSettingStatusForTest("listen", true, "bitcoin_conf", text, true)

        const page = createConnectionSettingsPage()
        const row = findChild(page, "listenSettingRow")
        const toggle = findChild(page, "listenSwitch")
        const info = findChild(page, "listenSettingRowSupportingText")
        verify(row !== null)
        verify(toggle !== null)
        verify(info !== null)
        verify(row.enabled)
        verify(toggle.enabled)
        compare(info.visible, true)
        compare(info.text, text)
    }

    function test_display_settings_hides_wallet_only_rows_when_wallet_disabled() {
        AppMode.walletEnabled = false
        const page = createTemporaryObject(displaySettingsComponent, this)
        verify(page !== null)

        const moneyFontRow = findChild(page, "displayMoneyFontRow")
        const hideAmountsRow = findChild(page, "displayHideAmountsRow")
        const displayUnitRow = findChild(page, "displayUnitRow")
        const languageRow = findChild(page, "displayLanguageRow")
        const transactionUrlsRow = findChild(page, "displayTransactionUrlsRow")
        verify(moneyFontRow !== null)
        verify(hideAmountsRow !== null)
        verify(displayUnitRow !== null)
        verify(languageRow !== null)
        verify(transactionUrlsRow !== null)

        compare(hideAmountsRow.visible, false)
        compare(displayUnitRow.visible, false)
        compare(transactionUrlsRow.visible, false)
        compare(moneyFontRow.showDivider, false)
        compare(languageRow.showDivider, false)

        AppMode.walletEnabled = true
        compare(hideAmountsRow.visible, true)
        compare(displayUnitRow.visible, true)
        compare(transactionUrlsRow.visible, true)
        compare(moneyFontRow.showDivider, true)
        compare(languageRow.showDivider, true)
    }

    function test_about_version_row_links_to_bitcoincore_download_page() {
        const page = createTemporaryObject(aboutSettingsComponent, this)
        verify(page !== null)

        const versionRow = findChild(page, "aboutVersionRow")
        verify(versionRow !== null)
        compare(versionRow.link, "https://bitcoincore.org/en/download/")
    }

    function test_proxy_settings_dirty_shows_connection_restart_notice() {
        const page = createConnectionSettingsPage()
        const notice = findChild(page, "connectionRestartNotice")
        verify(notice !== null)
        compare(notice.shown, false)

        optionsModel.proxySettingsDirty = true
        compare(notice.shown, true)

        page.onboardingModal = true
        compare(notice.shown, false)

        page.onboardingModal = false
        compare(notice.shown, true)

        optionsModel.proxySettingsDirty = false
        compare(notice.shown, false)

        optionsModel.connectionSettingsDirty = true
        compare(notice.shown, true)
    }
}
