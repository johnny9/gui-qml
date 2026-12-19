// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Window 2.15
import QtTest 1.2
import org.bitcoincore.qt 1.0
import "../../qml/pages/wallet"

TestCase {
    id: testCase
    name: "ExternalSignerSetup"
    when: windowShown
    visible: true
    width: 800
    height: 700

    Component {
        id: setupPageComponent

        ExternalSignerSetupPage {
            width: 760
            height: 640
            modalView: true
        }
    }

    Component {
        id: walletFormComponent

        ExternalSignerWalletForm {
            width: 760
            height: 640
            modalView: true
            canChangeSigner: true
        }
    }

    SignalSpy { id: readySpy; signalName: "ready" }
    SignalSpy { id: cancelSpy; signalName: "cancel" }
    SignalSpy { id: setupNeededSpy; signalName: "setupNeeded" }
    SignalSpy { id: changeSignerSpy; signalName: "changeSignerRequested" }

    property string executable: ""

    function settleSigners() {
        tryVerify(function() {
            walletController.advanceSignerForTest()
            return !ApplicationModels.signers.pending && !ApplicationModels.signers.saving
        })
    }

    function init() {
        executable = walletController.signerExecutableForTest()
        walletController.setSignerFixtureForTest(executable, "", "", "", false, false)
        ApplicationModels.signers.discardChanges()
        ApplicationModels.signers.refresh()
        tryVerify(function() {
            walletController.advanceSignerForTest()
            return ApplicationModels.signers.effectivePath === executable && !ApplicationModels.signers.pending
        })
        ApplicationModels.signers.discardChanges()
        readySpy.clear()
        cancelSpy.clear()
        setupNeededSpy.clear()
        changeSignerSpy.clear()
    }

    function test_setup_page_transitions_and_signals() {
        const page = createTemporaryObject(setupPageComponent, testCase.Window.window.contentItem)
        verify(page !== null)
        readySpy.target = page
        cancelSpy.target = page

        // Initially NoDevice (command responded, no device connected): button offers "Check again".
        compare(page.deviceReady, false)
        compare(page.primaryButtonText, "Check again")
        compare(page.primaryButtonEnabled, true)

        // When a device is connected and checked, button switches to "Use this device" and emits ready().
        walletController.setSignerFixtureForTest(executable, "0123abcd", "Ledger", "", false, false)
        page.primaryClicked()
        settleSigners()
        compare(page.deviceReady, true)
        compare(page.primaryButtonText, "Use this device")
        page.primaryClicked()
        compare(readySpy.count, 1)

        // Clearing path disables primary check button; closeClicked emits cancel().
        ApplicationModels.signers.editPath("")
        compare(page.deviceReady, false)
        compare(page.primaryButtonText, "Check device")
        compare(page.primaryButtonEnabled, false)

        page.closeClicked()
        compare(cancelSpy.count, 1)
    }

    function test_wallet_form_states_and_fallback_to_setup() {
        // Connected device shows device name and hides "Check again" secondary button.
        walletController.setSignerFixtureForTest(executable, "0123abcd", "Coldcard", "", false, false)
        ApplicationModels.signers.refresh()
        settleSigners()

        const form = createTemporaryObject(walletFormComponent, testCase.Window.window.contentItem)
        verify(form !== null)
        setupNeededSpy.target = form
        changeSignerSpy.target = form

        compare(form.deviceReady, true)
        verify(form.subheading.indexOf("Coldcard") !== -1)
        compare(form.secondaryButtonText, "")

        // Losing device shows prompt subheading and re-enables "Check again".
        walletController.setSignerFixtureForTest(executable, "", "", "", false, false)
        ApplicationModels.signers.refresh()
        settleSigners()
        compare(form.deviceReady, false)
        verify(form.subheading.indexOf("Connect and unlock") !== -1)
        compare(form.secondaryButtonText, "Check again")

        // When setupIfNotResponding is armed and command fails to respond, setupNeeded() fires.
        form.setupIfNotResponding = true
        walletController.setSignerFixtureForTest(executable, "", "", "command crashed", false, false)
        form.secondaryClicked()
        settleSigners()
        compare(setupNeededSpy.count, 1)
        compare(form.setupIfNotResponding, false)
    }
}
