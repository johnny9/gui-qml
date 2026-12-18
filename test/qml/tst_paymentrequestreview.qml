// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Controls 2.15
import QtTest 1.2
import org.bitcoincore.qt 1.0
import "../../qml/components"
import "../../qml/controls"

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
        id: desktopRequestsComponent
        DesktopRequestModel {}
    }

    Component {
        id: reviewHostComponent
        PaymentRequestReviewHost {}
    }

    Component {
        id: desktopRequestsBarComponent
        DesktopRequestsBar {}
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

    function test_review_actions_fit_or_stack_without_truncation_at_large_text_scale() {
        const savedScale = Theme.textScale
        try {
            Theme.textScale = 1.3
            const request = createRequest({address: "bcrt1qreviewaddress", hasAmount: true, amount: 100000})
            const popup = createTemporaryObject(reviewComponent, testCase, {request: request, canApply: true})
            popup.open()
            tryCompare(popup, "opened", true)
            verify(waitForRendering(popup.contentItem))

            const discardButton = findChild(popup, "paymentRequestReviewDiscardButton")
            const applyButton = findChild(popup, "paymentRequestReviewApplyButton")
            const discardLabel = findChild(discardButton, "paymentRequestReviewDiscardButtonLabel")
            const applyLabel = findChild(applyButton, "paymentRequestReviewApplyButtonLabel")
            verify(discardLabel !== null)
            verify(applyLabel !== null)

            // Narrower than the combined button widths: buttons stack to full width.
            const combinedWidth = discardButton.implicitWidth + applyButton.implicitWidth + Theme.space.m
            const stackedWidth = Math.max(240, Math.min(popup.width, Math.floor(combinedWidth) - 10))
            popup.implicitWidth = stackedWidth
            verify(waitForRendering(popup.contentItem))
            tryVerify(function() { return applyButton.y > discardButton.y })
            compare(discardButton.width, popup.availableWidth)
            compare(applyButton.width, popup.availableWidth)

            // Wide enough for both buttons side by side: neither label truncates.
            const wideEnough = Math.ceil(combinedWidth) + popup.leftPadding + popup.rightPadding + 20
            const wideHost = Qt.createQmlObject(
                "import QtQuick 2.15; Item { width: " + Math.max(900, wideEnough + 2 * popup.edgeMargin + 40) + "; height: 900 }",
                testCase)
            try {
                const widePopup = createTemporaryObject(reviewComponent, wideHost, {
                    parent: wideHost,
                    request: request,
                    canApply: true,
                    implicitWidth: wideEnough
                })
                widePopup.open()
                tryCompare(widePopup, "opened", true)
                verify(waitForRendering(widePopup.contentItem))

                const wideDiscard = findChild(widePopup, "paymentRequestReviewDiscardButton")
                const wideApply = findChild(widePopup, "paymentRequestReviewApplyButton")
                const wideDiscardLabel = findChild(wideDiscard, "paymentRequestReviewDiscardButtonLabel")
                const wideApplyLabel = findChild(wideApply, "paymentRequestReviewApplyButtonLabel")
                tryCompare(wideApply, "y", wideDiscard.y)
                compare(wideDiscardLabel.truncated, false)
                compare(wideApplyLabel.truncated, false)
            } finally {
                wideHost.destroy()
            }
        } finally {
            Theme.textScale = savedScale
        }
    }

    function test_host_opens_only_for_inspected_payment_requests() {
        const mailbox = createTemporaryObject(desktopRequestsComponent, testCase)
        verify(mailbox !== null)
        const host = createTemporaryObject(reviewHostComponent, testCase, {
            desktopRequests: mailbox,
            canApply: true,
            blocked: false
        })
        verify(host !== null)
        const popup = findChild(host, "desktopPaymentRequestReview")
        verify(popup !== null)
        compare(popup.visible, false)

        // A failed URI request must stay out of the payment-request review dialog
        // so the error in DesktopRequestsBar is not hidden behind a blank popup.
        const failed = BitcoinUri.requestImportText("bitcoin://invalid", null, null, testCase)
        verify(failed !== null)
        tryCompare(failed, "state", PaymentImportOperation.Failed)
        mailbox.pendingRequest = failed
        wait(0)
        compare(popup.visible, false)
        compare(popup.opened, false)

        // A PSBT inspection must not open the payment-request review dialog either.
        const psbt = BitcoinUri.captureImport(null, null, testCase)
        verify(psbt !== null)
        verify(psbt.requestFile("file:///tmp/sample.psbt"))
        tryCompare(psbt, "state", PaymentImportOperation.Inspecting)
        compare(psbt.sourceKind, PaymentImportOperation.PsbtSource)
        mailbox.pendingRequest = psbt
        wait(0)
        compare(popup.visible, false)
        compare(popup.opened, false)

        // A valid inspected payment URI opens the dialog.
        const valid = BitcoinUri.requestImportText("bitcoin:bcrt1qreviewhost", null, null, testCase)
        verify(valid !== null)
        tryCompare(valid, "state", PaymentImportOperation.Inspecting)
        compare(valid.sourceKind, PaymentImportOperation.PaymentSource)
        mailbox.pendingRequest = valid
        tryCompare(popup, "opened", true)
        compare(findChild(popup, "paymentRequestReviewAddress").address, "bcrt1qreviewhost")
    }

    function test_desktop_requests_bar_hides_while_payment_review_is_shown() {
        const mailbox = createTemporaryObject(desktopRequestsComponent, testCase)
        verify(mailbox !== null)
        const host = createTemporaryObject(reviewHostComponent, testCase, {
            desktopRequests: mailbox,
            canApply: false,
            blocked: false
        })
        verify(host !== null)
        const bar = createTemporaryObject(desktopRequestsBarComponent, testCase, {
            desktopRequests: mailbox,
            suppressedByReview: Qt.binding(function() { return host.showingReview })
        })
        verify(bar !== null)

        // Inspecting a PSBT keeps the bar visible because the payment-request modal stays closed.
        const psbt = BitcoinUri.captureImport(null, null, testCase)
        verify(psbt.requestFile("file:///tmp/sample.psbt"))
        tryCompare(psbt, "state", PaymentImportOperation.Inspecting)
        mailbox.pendingRequest = psbt
        compare(host.showingReview, false)
        compare(bar.visible, true)

        // Inspecting a valid payment request shows the modal and hides the duplicate bar.
        const valid = BitcoinUri.requestImportText("bitcoin:bcrt1qreviewhidebar", null, null, testCase)
        tryCompare(valid, "state", PaymentImportOperation.Inspecting)
        mailbox.pendingRequest = valid
        tryCompare(host, "showingReview", true)
        compare(bar.visible, false)

        // If the review modal is blocked by another overlay, the bar remains available.
        host.blocked = true
        tryCompare(host, "showingReview", false)
        compare(bar.visible, true)
    }
}
