// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

import QtQuick 2.15
import QtQuick.Controls 2.15
import org.bitcoincore.qt 1.0

// The review of the desktop request being inspected (#934). Wallet builds
// only; it shows while the request is inspected and nothing holds the window.
Item {
    id: root

    property bool canApply: false
    property bool blocked: false
    property DesktopRequestModel desktopRequests: ApplicationModels.desktopRequestModel
    readonly property bool showingReview: reviewPopup.visible

    signal applyRequested()

    PaymentRequestReviewPopup {
        id: reviewPopup
        objectName: "desktopPaymentRequestReview"
        parent: Overlay.overlay
        dismissible: false
        request: root.desktopRequests !== null ? root.desktopRequests.pendingRequest : null
        visible: !root.blocked && request !== null && !root.desktopRequests.pendingRequestLoading
            && request.sourceKind === PaymentImportOperation.PaymentSource
            && request.state === PaymentImportOperation.Inspecting
        canApply: root.canApply && root.desktopRequests !== null && root.desktopRequests.canContinue
        onApplyRequested: root.applyRequested()
        onDiscardRequested: if (root.desktopRequests) root.desktopRequests.closePendingRequest()
    }
}
