// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Controls 2.15
import QtTest 1.2
import org.bitcoincore.qt 1.0
import "../../qml/components"

// #934: an incoming payment request is shown before it fills in Send.
TestCase {
    id: testCase
    name: "PaymentRequestReview"
    when: windowShown
    width: 640
    height: 900
    visible: true

    Component {
        id: reviewComponent
        PaymentRequestReviewPopup {
            parent: Overlay.overlay
            dismissible: false
        }
    }

    Component {
        id: spyComponent
        SignalSpy {}
    }

    function createRequest(fields) {
        const request = BitcoinUri.requestImportText("bitcoin:bcrt1qreview", null, null, testCase)
        verify(request !== null)
        for (const key in fields) request[key] = fields[key]
        return request
    }

    function test_review_shows_the_request_as_written() {
        const request = createRequest({address: "bcrt1qreviewaddress", publicLabel: "<b>Alice</b>",
                                       hasAmount: true, amount: 123450000})
        const popup = createTemporaryObject(reviewComponent, testCase, {request: request, canApply: true})
        popup.open()
        tryCompare(popup, "opened", true)
        compare(findChild(popup, "paymentRequestReviewAddress").address, "bcrt1qreviewaddress")
        const label = findChild(popup, "paymentRequestReviewLabel")
        compare(label.text, "<b>Alice</b>")
        compare(label.textFormat, Text.PlainText)
        verify(findChild(popup, "paymentRequestReviewAmount").text.indexOf("1.2345") >= 0)
        verify(!findChild(popup, "paymentRequestReviewNoWallet").visible)
        verify(findChild(popup, "paymentRequestReviewApplyButton").enabled)
        const apply = createTemporaryObject(spyComponent, testCase, {target: popup, signalName: "applyRequested"})
        findChild(popup, "paymentRequestReviewApplyButton").clicked()
        compare(apply.count, 1)
    }

    function test_review_without_an_amount_keeps_the_form_amount() {
        const request = createRequest({address: "bcrt1qreviewaddress", hasAmount: false})
        const popup = createTemporaryObject(reviewComponent, testCase, {request: request, canApply: true})
        popup.open()
        tryCompare(popup, "opened", true)
        compare(findChild(popup, "paymentRequestReviewAmount").text, "Not specified, keeps the amount in the form")
        verify(!findChild(popup, "paymentRequestReviewLabel").visible)
    }

    function test_review_without_a_wallet_waits() {
        const request = createRequest({address: "bcrt1qreviewaddress"})
        const popup = createTemporaryObject(reviewComponent, testCase, {request: request, canApply: false})
        popup.open()
        tryCompare(popup, "opened", true)
        verify(findChild(popup, "paymentRequestReviewNoWallet").visible)
        verify(!findChild(popup, "paymentRequestReviewApplyButton").enabled)
        const discard = createTemporaryObject(spyComponent, testCase, {target: popup, signalName: "discardRequested"})
        findChild(popup, "paymentRequestReviewDiscardButton").clicked()
        findChild(popup, "paymentRequestReviewCloseButton").clicked()
        compare(discard.count, 2)
        // It is shown by its owner's binding, so its own actions do not close it.
        verify(popup.opened)
        keyClick(Qt.Key_Escape)
        verify(popup.opened)
    }
}
