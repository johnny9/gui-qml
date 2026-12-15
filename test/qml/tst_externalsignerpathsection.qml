// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Window 2.15
import QtTest 1.2
import org.bitcoincore.qt 1.0
import "../../qml/components"
import "../../qml/pages/settings"

TestCase {
    id: testCase
    name: "ExternalSignerPathSection"
    when: windowShown
    width: 720
    height: 640

    Component {
        id: sectionComponent
        ExternalSignerPathSection {
            width: 640
            title: "Signer executable"
            onPathEdited: function(text) { discovery.editPath(text) }
            onCheckRequested: discovery.check()
        }
    }

    Component {
        id: settingsPageComponent
        ExternalSignerSettingsPage {
            width: 640
            height: 540
        }
    }

    property string executable: ""

    function init() {
        executable = walletController.signerExecutableForTest()
        // A saved path that has not been checked.
        walletController.setSignerFixtureForTest(executable, "", "", "", false, false)
        // An earlier case's edit does not carry over.
        ApplicationModels.signers.discardChanges()
        ApplicationModels.signers.refresh()
        tryVerify(function() { walletController.advanceSignerForTest(); return ApplicationModels.signers.effectivePath === executable })
        ApplicationModels.signers.discardChanges()
    }

    function value(section, row) { return findChild(section, "externalSigner" + row + "RowValue").text }

    function settle(section) { tryVerify(function() { walletController.advanceSignerForTest(); return !section.checking }) }
    function check(section) {
        settle(section)
        verify(section.canCheck)
        section.check()
        settle(section)
    }

    function test_states_follow_the_last_check() {
        const section = createTemporaryObject(sectionComponent, testCase.Window.window.contentItem)
        compare(section.pathText, executable)
        // No device: the command responds, the device row guides.
        check(section)
        compare(section.status, SignerDiscoveryModel.NoDevice)
        compare(value(section, "Command"), "Responding")
        compare(findChild(section, "externalSignerDeviceRow").visible, true)
        compare(value(section, "Device"), "None found")
        compare(findChild(section, "externalSignerDeviceRow").supportingText, "Connect and unlock your device, then check again.")

        walletController.setSignerFixtureForTest(executable, "0123abcd", "Ledger", "", false, false)
        check(section)
        compare(section.status, SignerDiscoveryModel.Ready)
        compare(value(section, "Device"), "Ledger")
        verify(section.deviceReady)

        // A device that answers with an error is not a broken command.
        walletController.setSignerFixtureForTest(executable, "", "", "'" + executable + "' error: Device is locked", false, false)
        check(section)
        compare(section.status, SignerDiscoveryModel.DeviceNotReady)
        verify(section.commandResponding)
        compare(value(section, "Device"), "Not ready")
        compare(findChild(section, "externalSignerDeviceRow").supportingText, "Your device isn't ready: Device is locked")

        walletController.setSignerFixtureForTest(executable, "", "", "the command crashed", false, false)
        check(section)
        compare(section.status, SignerDiscoveryModel.NotResponding)
        compare(value(section, "Command"), "Not responding")
        compare(findChild(section, "externalSignerDeviceRow").visible, false)
        compare(findChild(section, "externalSignerCommandRow").errorText, "the command crashed")
    }

    function test_an_edit_is_not_checked_until_asked() {
        const section = createTemporaryObject(sectionComponent, testCase.Window.window.contentItem)
        walletController.setSignerFixtureForTest(executable, "0123abcd", "Ledger", "", false, false)
        check(section)
        compare(section.status, SignerDiscoveryModel.Ready)
        ApplicationModels.signers.editPath(walletController.alternateSignerExecutableForTest())
        compare(section.status, SignerDiscoveryModel.NotChecked)
        compare(value(section, "Command"), "Not checked")
        compare(findChild(section, "externalSignerDeviceRow").visible, false)
        walletController.advanceSignerForTest()
        compare(section.status, SignerDiscoveryModel.NotChecked)
        // Checking saves the edit, then runs it.
        check(section)
        compare(walletController.signerConfigurationWrites > 0, true)
        compare(section.status, SignerDiscoveryModel.Ready)
        ApplicationModels.signers.discardChanges()
    }

    function test_browse_fills_in_the_local_path() {
        const section = createTemporaryObject(sectionComponent, testCase.Window.window.contentItem)
        settle(section)
        const reads = walletController.signerEnumerationCalls
        ApplicationModels.signers.editPath("")
        compare(section.pathText, "")
        // The dialog's file URL becomes the path the signer runs as.
        findChild(section, "externalSignerBrowseButton").clicked()
        findChild(section, "externalSignerPathDialog").selectAndAccept(walletController.alternateSignerExecutableUrlForTest())
        compare(section.pathText, walletController.alternateSignerExecutableForTest())
        compare(section.status, SignerDiscoveryModel.NotChecked)
        // Choosing a file does not check it.
        walletController.advanceSignerForTest()
        compare(walletController.signerEnumerationCalls, reads)
        ApplicationModels.signers.discardChanges()
    }

    function test_clear_button_removes_configured_signer() {
        const page = createTemporaryObject(settingsPageComponent, testCase.Window.window.contentItem)
        verify(page !== null)
        const section = findChild(page, "externalSignerPathSection")
        verify(section !== null)
        settle(section)
        const clearButton = findChild(page, "externalSignerClearButton")
        const checkButton = findChild(page, "externalSignerCheckDeviceButton")
        verify(clearButton !== null)
        verify(checkButton !== null)
        compare(clearButton.visible, true)
        compare(clearButton.enabled, true)
        compare(clearButton.implicitHeight, checkButton.implicitHeight)
        clearButton.clicked()
        settle(section)
        compare(section.pathText, "")
        compare(clearButton.visible, false)
    }
}
