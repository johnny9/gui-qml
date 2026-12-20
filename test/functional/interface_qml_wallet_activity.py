#!/usr/bin/env python3
# Copyright (c) 2026 The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Sign, browse addresses, receive a payment and reopen its receipt after restart."""

import json
import os
from pathlib import Path
from qml_process_checks import check_gui_exit
from qml_scenarios import run_scenarios
from qml_smoke_lib import (
    create_request,
    create_wallet,
    open_receive,
    open_wallet_selector,
    open_wallet_settings,
    request_qr_payload,
    select_wallet,
    stop_gui_checked,
    wait_until,
    wallet_scenario,
)
from qml_wallet_test_lib import (
    rpc_call,
)
from urllib.parse import urlparse


def receive_smoke(harness, checkpoint):
    """Exercise a real payment request and its persisted receipt."""
    harness.start_gui()
    gui = harness.driver
    gui.wait_for_property("walletBadge", "loading", False, timeout_ms=30000)
    rpc_call(harness.gui_rpc_port, "createwallet", {"wallet_name": "payer"})
    mining_address = rpc_call(harness.gui_rpc_port, "getnewaddress", wallet="payer")
    rpc_call(harness.gui_rpc_port, "generatetoaddress", [101, mining_address])
    rpc_call(harness.gui_rpc_port, "createwallet", {"wallet_name": "receiver", "passphrase": "activity password"})
    select_wallet(gui, "receiver")
    address = rpc_call(harness.gui_rpc_port, "getnewaddress", ["Smoke signing address", "legacy"], wallet="receiver")
    open_wallet_settings(gui)
    gui.click("walletSignVerifyMessageRow")
    gui.wait_for_page("signVerifyMessagePage")
    gui.set_text("signMessageAddressField", address)
    gui.set_text("signMessageMessageField", "Smoke test message")
    gui.click("signMessageButton")
    gui.wait_for_property("signMessagePassphrasePopup", "opened", True)
    gui.set_text("signMessagePassphraseField", "activity password")
    gui.click("signMessagePassphraseConfirmButton")
    gui.wait_for_property("signMessageSignatureOutput", "visible", True)
    signature = gui.get_text("signMessageSignatureText")
    assert signature
    gui.click("verifyMessageTab")
    gui.set_text("verifyMessageAddressField", address)
    gui.set_text("verifyMessageMessageField", "Smoke test message")
    gui.set_text("verifyMessageSignatureField", signature)
    gui.click("verifyMessageButton")
    gui.wait_for_property("verifyMessageResultText", "text", "Message verified successfully.")
    checkpoint("message signed and verified")

    gui.click("signVerifyMessageBackButton")
    gui.wait_for_page("walletSettingsPage")
    gui.click("walletAddressesRow")
    gui.wait_for_page("addressListPage")
    gui.wait_for_property("addressListView", "count", lambda count: count > 0)
    gui.click_list_item("addressListView", 0, "addressRowDetailsButton")
    gui.wait_for_property("addressDetailsPopup", "opened", True)
    assert gui.get_property("addressDetails", "address") == address
    gui.invoke("addressDetailsPopup", "close")
    gui.wait_for_property("addressDetailsPopup", "visible", False)
    checkpoint("wallet address opened")

    open_receive(gui)
    create_request(gui, "0.0001", "Alice", "pizza", note_self="Private lunch note")
    address = urlparse(request_qr_payload(gui)).path
    assert rpc_call(harness.gui_rpc_port, "getaddressinfo", [address], wallet="receiver")["ismine"]
    checkpoint("payment request created")

    qr_path = Path(harness.tmpdir) / "payment-qr.png"
    gui.wait_for_property("paymentRequestModal/savedRequestExportQrButton", "enabled", True)
    original_request = gui.get_property("paymentRequestModal", "openedEditor.requestId")
    gui.click("paymentRequestModal/paymentRequestMoreButton")
    gui.wait_for_property("paymentRequestModal/paymentRequestMoreMenu", "opened", True)
    gui.click("paymentRequestModal/savedRequestExportQrButton")
    gui.wait_for_property("paymentRequestModal/savedRequestPngDialog", "visible", True)
    assert gui.get_property("paymentRequestModal/savedRequestPngDialog", "contextObject.choosing") is True
    assert gui.invoke_property_object("paymentRequestModal/savedRequestPngDialog", "contextObject", "choose", [qr_path.as_uri()]) is True

    def original_png_written():
        assert gui.get_property("paymentRequestModal", "openedEditor.requestId") == original_request
        if gui.get_property("paymentRequestModal/savedRequestPngDialog", "contextObject.saved"):
            return True
        # A save that stopped without writing reports why.
        assert gui.get_property("paymentRequestModal/savedRequestPngDialog", "contextObject.busy"), \
            gui.get_property("paymentRequestModal/savedRequestPngDialog", "contextObject.error")
        return False

    wait_until(original_png_written, "the original QR export's confirmed write")
    assert gui.get_property("paymentRequestModal/savedRequestPngDialog", "contextObject.finalPath") == str(qr_path)
    assert gui.get_property("paymentRequestModal/savedRequestPngDialog", "contextObject.error") in (None, "")
    gui.invoke("paymentRequestModal/savedRequestPngDialog", "close")
    gui.wait_for_property("paymentRequestModal/savedRequestPngDialog", "visible", False)
    assert qr_path.is_file() and qr_path.read_bytes().startswith(bytes.fromhex("89504e470d0a1a0a"))
    checkpoint("payment QR exported")

    txid = rpc_call(harness.gui_rpc_port, "sendtoaddress", {
        "address": address, "amount": 0.00001, "fee_rate": 1,
    }, wallet="payer")
    gui.wait_for_property("paymentRequestModal", "openedEditor.payments.fresh", True, timeout_ms=30000)
    gui.wait_for_property("paymentRequestModal/savedRequestPaymentStatus", "text", "Payment received", timeout_ms=30000)
    gui.click("paymentRequestModal/savedRequestCloseButton")
    gui.wait_for_property("paymentRequestModal", "visible", False)
    checkpoint("request received a payment")

    gui.click("activityTabButton")
    gui.wait_for_property("activityMoreButton", "visible", True)
    assert gui.get_property("activityExportPathField", "text") == ""
    gui.click("activityMoreButton")
    gui.wait_for_property("activityMoreMenu", "opened", True)
    # Export is disabled while Activity refreshes after the received payment.
    gui.wait_for_property("activityExportButton", "enabled", True, timeout_ms=30000)
    gui.click("activityExportButton")
    gui.wait_for_property("activityExportDialog", "visible", True, timeout_ms=20000)
    gui.invoke("activityExportDialog", "close")
    gui.wait_for_property("activityExportDialog", "visible", False)
    assert harness.gui_process.poll() is None
    checkpoint("native or fallback export dialog opened and closed")

    stop_gui_checked(harness)
    harness.start_gui()
    gui = harness.driver
    gui.wait_for_property("walletBadge", "loading", False, timeout_ms=30000)
    select_wallet(gui, "receiver")
    gui.click("activityTabButton")
    gui.set_text("activitySearchField", txid)
    gui.wait_for_property(f"activityItem_{txid}", "visible", True, timeout_ms=30000)
    gui.click_list_item("activityListView", 0, "activityRowOpenButton")
    gui.wait_for_page("activityDetailsPage")
    gui.wait_for_property("activityDetailsPage", "detailsLoading", False, timeout_ms=30000)
    gui.wait_for_property(f"transactionFlowRequest_{original_request}", "visible", True)
    gui.click(f"transactionFlowRequest_{original_request}")
    gui.wait_for_property("transactionPaymentRequestModal", "opened", True)
    gui.wait_for_property("transactionPaymentRequestModal", "openedEditor.payments.fresh", True)
    gui.wait_for_property("transactionPaymentRequestModal/savedRequestPaymentStatus", "text", "Payment received")
    assert gui.get_property("transactionPaymentRequestModal", "openedEditor.requestId") == original_request
    assert gui.get_property("transactionPaymentRequestModal", "openedEditor.address") == address
    assert gui.get_property("transactionPaymentRequestModal", "openedEditor.privateNote.text") == "Private lunch note"
    checkpoint("receipt reopened from Activity after restart")

def typed_receipt_restart(harness, checkpoint):
    """Keep current credit and durable address-use distinct across real restart."""
    def checked_stop(phase):
        process = harness.gui_process
        harness.stop_gui()
        assert process is not None
        stdout, stderr = process.communicate()
        if os.getenv("QML_TEST_ARTIFACTS"):
            output = Path(os.environ["QML_TEST_ARTIFACTS"]) / "typed-current-receipt-reorg-restart" / "processes"
            output.mkdir(parents=True, exist_ok=True)
            (output / f"{phase}.stdout").write_bytes(stdout)
            (output / f"{phase}.stderr").write_bytes(stderr)
            (output / f"{phase}.json").write_text(json.dumps({
                "pid": process.pid, "command": process.args,
                "exit": process.returncode, "socket_path": harness.socket_path,
            }, indent=2) + "\n", encoding="utf-8")
        check_gui_exit(process.returncode, stderr.decode("utf-8", errors="replace"), socket_path=harness.socket_path)

    harness.start_gui()
    create_wallet(harness, "receipt-restart", "receipt password")
    gui = harness.driver
    gui.click("receiveTabButton")
    gui.wait_for_property("receiveAmountInput", "visible", True, timeout_ms=30000)
    gui.set_text("receiveAmountInput", "1.0")
    gui.invoke("receiveAmountInput", "editingFinished")
    gui.set_text("receiveMessageInput", "Original public invoice")
    gui.set_text("receivePrivateNoteInput", "Original private receipt note")
    gui.wait_for_property("receiveSaveRequestButton", "enabled", True)
    gui.click("receiveSaveRequestButton")
    gui.wait_for_property("paymentRequestModal", "opened", True, timeout_ms=30000)
    request_id = gui.get_property("paymentRequestModal", "openedEditor.requestId")
    address = gui.get_property("paymentRequestModal", "openedEditor.address")
    assert request_id and address
    gui.wait_for_property("paymentRequestModal", "openedEditor.payments.fresh", True)
    assert gui.get_property("paymentRequestModal", "openedEditor.payments.receivedAmountSatoshi") == 0
    checkpoint("original typed request is awaiting a current receipt")

    block = rpc_call(harness.gui_rpc_port, "generatetoaddress", [1, address])[0]
    rpc_call(harness.gui_rpc_port, "syncwithvalidationinterfacequeue")
    gui.wait_for_property("paymentRequestModal", "openedEditor.payments.receivedAmountSatoshi", 5_000_000_000, timeout_ms=30000)
    gui.wait_for_property("paymentRequestModal", "openedEditor.payments.fresh", True)
    gui.wait_for_property("paymentRequestModal", "openedEditor.historicallyUsed", True)
    gui.wait_for_property("savedRequestPaymentStatus", "text", "Payment received")
    gui.wait_for_property("savedRequestCopyUriButton", "enabled", False)
    rpc_call(harness.gui_rpc_port, "invalidateblock", [block])
    rpc_call(harness.gui_rpc_port, "syncwithvalidationinterfacequeue")
    gui.wait_for_property("paymentRequestModal", "openedEditor.payments.receivedAmountSatoshi", 0, timeout_ms=30000)
    gui.wait_for_property("paymentRequestModal", "openedEditor.payments.fresh", True)
    gui.wait_for_property("savedRequestPaymentStatus", "text", "Awaiting payment")
    gui.wait_for_property("savedRequestHistoricalUseNotice", "visible", True)
    gui.wait_for_property("savedRequestCopyUriButton", "enabled", False)
    checkpoint("reorg removes current credit without rearming the used address")

    # Stop with the original view still open; no dialog dismissal or GUI
    # destruction is required for native shutdown and persisted receipt facts.
    checked_stop("before-restart")
    harness.start_gui()
    gui = harness.driver
    select_wallet(gui, "receipt-restart")
    gui.click("activityTabButton")
    gui.wait_for_property(f"activityRequest_{request_id}", "visible", True, timeout_ms=30000)
    gui.wait_for_property("activityFilterProxyModel", "busy", False)
    gui.wait_for_property("activityStack", "walletViewActive", True)
    inventory = gui.get_model_row("activityListView", "model")
    original_row = gui.get_model_row("activityListView", "model", 0, "requestId",
                                     model_id=inventory["modelId"], expected_rows=inventory["rowCount"])
    assert original_row["value"] == request_id, "The original pending request must own the first Activity row"
    assert gui.get_property(f"activityRequest_{request_id}", "requestId") == request_id
    if os.getenv("QML_TEST_ARTIFACTS"):
        output = Path(os.environ["QML_TEST_ARTIFACTS"]) / "typed-current-receipt-reorg-restart"
        output.mkdir(parents=True, exist_ok=True)
        (output / "restart-row-intent.json").write_text(json.dumps({
            "inventory": inventory, "original_row": original_row, "request_id": request_id,
            "address": address, "target": "activityListView[0].activityRowOpenButton",
            "row_geometry": {key: gui.get_property(f"activityRequest_{request_id}", key)
                             for key in ("x", "y", "width", "height", "visible")},
            "content_y": gui.get_property("activityListView", "contentY"),
        }, indent=2) + "\n", encoding="utf-8")
    # Target the actual row's AbstractButton, as the existing Activity restart
    # journey does. Clicking the passive Item can report a sent mouse event
    # without an activated signal when its center is clipped or intercepted.
    gui.click_list_item("activityListView", 0, "activityRowOpenButton")
    gui.wait_for_property("paymentRequestModal", "opened", True, timeout_ms=30000)
    gui.wait_for_property("paymentRequestModal", "openedEditor.payments.fresh", True)
    assert gui.get_property("paymentRequestModal", "openedEditor.requestId") == request_id
    assert gui.get_property("paymentRequestModal", "openedEditor.address") == address
    assert gui.get_property("paymentRequestModal", "openedEditor.payments.receivedAmountSatoshi") == 0
    assert gui.get_property("paymentRequestModal", "openedEditor.historicallyUsed") is True
    assert gui.get_property("paymentRequestModal", "openedEditor.privateNote.text") == "Original private receipt note"
    gui.wait_for_property("savedRequestPaymentStatus", "text", "Awaiting payment")
    gui.wait_for_property("savedRequestCopyUriButton", "enabled", False)
    checkpoint("exact original request and historical use survived process restart")

    rpc_call(harness.gui_rpc_port, "reconsiderblock", [block])
    rpc_call(harness.gui_rpc_port, "syncwithvalidationinterfacequeue")
    gui.wait_for_property("paymentRequestModal", "openedEditor.payments.receivedAmountSatoshi", 5_000_000_000, timeout_ms=30000)
    gui.wait_for_property("paymentRequestModal", "openedEditor.payments.fresh", True)
    gui.wait_for_property("savedRequestPaymentStatus", "text", "Payment received")
    assert gui.get_property("paymentRequestModal", "openedEditor.requestId") == request_id
    gui.wait_for_property("savedRequestCopyUriButton", "enabled", False)
    checkpoint("reconsidered receipt updates the retained original view")
    checked_stop("after-restart")


def _assert_no_rendered_sentinel(gui, needles, context):
    """Fail if any visibly rendered text item contains any sentinel substring."""
    leaks = []
    for needle in needles:
        for loc in gui.text_locations(needle, rendered_only=True):
            leaks.append((needle, loc))
    assert not leaks, f"Unmasked sentinel amount visible on {context}: {leaks}"


def _toggle_hide_amounts(gui, expected_checked):
    gui.click("desktopWalletSettingsTabButton")
    gui.wait_for_property("desktopWalletSettingsTabButton", "checked", True)
    gui.click("settingsSidebar_display")
    gui.wait_for_property("displayHideAmountsRowSwitch", "visible", True, timeout_ms=15000)
    if gui.get_property("displayHideAmountsRow", "checked") != expected_checked:
        gui.click("displayHideAmountsRowSwitch")
        gui.wait_for_property("displayHideAmountsRow", "checked", expected_checked, timeout_ms=10000)


def hide_amounts_privacy_mask(harness, checkpoint):
    """Verify Hide amounts masks balances, activity, details, Complete entry, saved requests, coins, and addresses while Send Review stays unmasked."""
    mask_text = "\u2217" * 10
    sentinel_btc = "0.12345678"
    sentinel_sat = "12345678"
    send_sentinel_btc = "0.02345678"
    sentinels = (sentinel_btc, sentinel_sat)

    harness.start_gui()
    gui = harness.driver
    gui.wait_for_property("walletBadge", "loading", False, timeout_ms=30000)

    rpc_call(harness.gui_rpc_port, "createwallet", {"wallet_name": "payer"})
    mining_address = rpc_call(harness.gui_rpc_port, "getnewaddress", wallet="payer")
    rpc_call(harness.gui_rpc_port, "generatetoaddress", [101, mining_address])
    rpc_call(harness.gui_rpc_port, "createwallet", {"wallet_name": "privacy"})
    select_wallet(gui, "privacy")

    # Create a payment request with a unique sentinel amount and pay it.
    open_receive(gui)
    create_request(gui, sentinel_btc, "Privacy Alice", "Sentinel invoice", note_self="Private sentinel note")
    request_id = gui.get_property("paymentRequestModal", "openedEditor.requestId")
    assert request_id
    address = urlparse(request_qr_payload(gui)).path
    txid = rpc_call(harness.gui_rpc_port, "sendtoaddress", {
        "address": address, "amount": float(sentinel_btc), "fee_rate": 1,
    }, wallet="payer")
    rpc_call(harness.gui_rpc_port, "generatetoaddress", [1, mining_address])
    gui.wait_for_property("paymentRequestModal", "openedEditor.payments.fresh", True, timeout_ms=30000)
    gui.wait_for_property("paymentRequestModal/savedRequestPaymentStatus", "text", "Payment received", timeout_ms=30000)
    gui.click("paymentRequestModal/savedRequestCloseButton")
    gui.wait_for_property("paymentRequestModal", "visible", False)
    checkpoint("sentinel payment request funded and confirmed")

    # Enable Hide amounts via Display settings.
    _toggle_hide_amounts(gui, True)
    checkpoint("Hide amounts enabled in Display settings")

    # 1. WalletBadge balance and WalletSelect popup balances.
    gui.wait_for_property("walletBadgeBalanceText", "displayText", mask_text, timeout_ms=10000)
    assert gui.get_property("walletBadgeBalanceText", "amountHidden") is True
    open_wallet_selector(gui)
    gui.wait_for_property("walletSelectStatus_privacy", "displayText", mask_text, timeout_ms=10000)
    assert gui.get_property("walletSelectStatus_privacy", "amountHidden") is True
    _assert_no_rendered_sentinel(gui, sentinels, "WalletSelect popup")
    gui.invoke("walletSelectPopup", "close")
    gui.wait_for_property("walletSelectPopup", "visible", False)
    checkpoint("WalletBadge and WalletSelect masked")

    # 2. Activity list page and Activity row.
    gui.click("activityTabButton")
    gui.wait_for_property(f"activityItem_{txid}", "visible", True, timeout_ms=30000)
    gui.settle()
    _assert_no_rendered_sentinel(gui, sentinels, "ActivityListPage")
    checkpoint("ActivityListPage masked")

    # 3. TransactionDetail: header, flow diagram, expanded All inputs / All outputs / All actions,
    #    Overview/Details grid, Complete entry popup (including nested paymentRequests), and
    #    reopened saved paid payment request modal.
    gui.click_list_item("activityListView", 0, "activityRowOpenButton")
    gui.wait_for_page("activityDetailsPage")
    gui.wait_for_property("activityDetailsPage", "detailsLoading", False, timeout_ms=30000)
    gui.wait_for_property("transactionSummaryAmount", "displayText", mask_text, timeout_ms=10000)
    _assert_no_rendered_sentinel(gui, sentinels, "TransactionDetail collapsed")

    gui.click("transactionDetailsToggle")
    for node_name in ("transactionAllInputsNode_0", "transactionAllOutputsNode_0", "transactionAllActionsNode_0"):
        gui.wait_for_property(node_name, "visible", True, timeout_ms=15000)
    gui.settle()
    _assert_no_rendered_sentinel(gui, sentinels, "TransactionDetail expanded lists and details")

    gui.click("transactionAllOutputsEntry_0")
    gui.wait_for_property("transactionEntryPopup", "opened", True, timeout_ms=15000)
    gui.wait_for_property("transactionEntryPopup", "loading", False, timeout_ms=15000)
    assert gui.get_property("transactionEntryPopup", "hidesAmounts") is True
    assert gui.get_property("transactionEntryPopup", "amountsHidden") is True
    gui.settle()
    _assert_no_rendered_sentinel(gui, sentinels, "TransactionEntryPopup (Complete entry)")
    gui.invoke("transactionEntryPopup", "close")
    gui.wait_for_property("transactionEntryPopup", "visible", False)

    gui.invoke("activityDetailsPage", "openPaymentRequestDetail", [request_id])
    gui.wait_for_property("transactionPaymentRequestModal", "opened", True, timeout_ms=15000)
    gui.wait_for_property("transactionPaymentRequestModal", "openedEditor.payments.fresh", True, timeout_ms=30000)
    gui.wait_for_property("transactionPaymentRequestModal/savedRequestReceivedAmount", "displayText", mask_text, timeout_ms=10000)
    assert gui.get_enum_property("transactionPaymentRequestModal/receiveAmountInput", "echoMode")["key"] == "NoEcho"
    assert gui.get_property("transactionPaymentRequestModal/receiveAmountInputMask", "visible") is True
    gui.settle()
    _assert_no_rendered_sentinel(gui, sentinels, "ReceiveRequestModal (saved paid request)")
    gui.click("transactionPaymentRequestModal/savedRequestCloseButton")
    gui.wait_for_property("transactionPaymentRequestModal", "visible", False)
    checkpoint("TransactionDetail, Complete entry, and saved payment request masked")

    # 4. WalletCoins page.
    open_wallet_settings(gui)
    gui.click("walletCoinsRow")
    gui.wait_for_page("walletCoinsPage")
    gui.wait_for_property("coinSelectionListView", "count", lambda count: count > 0, timeout_ms=20000)
    gui.settle()
    _assert_no_rendered_sentinel(gui, sentinels, "WalletCoins")
    gui.click("walletCoinsBackButton")
    gui.wait_for_page("walletSettingsPage")
    checkpoint("WalletCoins masked")

    # 5. AddressBook and AddressDetails popup (enable "Show used addresses" so the funded address is listed).
    gui.click("walletAddressesRow")
    gui.wait_for_page("addressListPage")
    gui.click("addressesMenuButton")
    gui.wait_for_property("addressesShowUsedToggle", "visible", True, timeout_ms=10000)
    gui.click("addressesShowUsedToggle")
    gui.invoke("addressesPageMenu", "close")
    gui.wait_for_property("addressesPageMenu", "visible", False, timeout_ms=10000)
    gui.wait_for_property("addressListView", "count", lambda count: count > 0, timeout_ms=20000)
    gui.settle()
    _assert_no_rendered_sentinel(gui, sentinels, "AddressListPage")
    gui.click_list_item("addressListView", 0, "addressRowDetailsButton")
    gui.wait_for_property("addressDetailsPopup", "opened", True, timeout_ms=15000)
    gui.wait_for_property("addressDetailsAmountRow", "visible", True, timeout_ms=10000)
    gui.settle()
    _assert_no_rendered_sentinel(gui, sentinels, "AddressDetails popup")
    gui.invoke("addressDetailsPopup", "close")
    gui.wait_for_property("addressDetailsPopup", "visible", False)
    checkpoint("AddressListPage and AddressDetails masked")

    # 6. Send Review MUST remain unmasked even while Hide amounts is ON.
    send_dest = rpc_call(harness.gui_rpc_port, "getnewaddress", wallet="payer")
    gui.click("sendTabButton")
    gui.wait_for_property("sendAddressInput", "visible", True, timeout_ms=15000)
    gui.set_text("sendAddressInput", send_dest)
    gui.set_text("sendAmountInput", send_sentinel_btc)
    gui.invoke("sendAmountInput", "editingFinished")
    gui.wait_for_property("sendReviewButton", "enabled", True, timeout_ms=20000)
    gui.click("sendReviewButton")
    gui.wait_for_page("sendTransactionReviewPage")
    gui.wait_for_property("sendTransactionReviewRecipient0Amount", "visible", True, timeout_ms=15000)
    assert gui.get_property("sendReviewEntryPopup", "hidesAmounts") is False
    assert gui.get_property("sendReviewEntryPopup", "amountsHidden") is False
    rendered_send = gui.text_locations(send_sentinel_btc, rendered_only=True)
    assert rendered_send, \
        f"Expected SendTransactionReview to keep send amount unmasked; rendered_locations={rendered_send}"
    checkpoint("SendTransactionReview remains unmasked while Hide amounts is enabled")
    gui.click("sendTransactionReviewCloseButton")
    gui.wait_for_property("sendTransactionReviewPage", "visible", False, timeout_ms=15000)

    # 7. Disabling Hide amounts restores real values in WalletBadge and Activity.
    _toggle_hide_amounts(gui, False)
    gui.wait_for_property("walletBadgeBalanceText", "amountHidden", False, timeout_ms=10000)
    wait_until(
        lambda: sentinel_btc in gui.get_property("walletBadgeBalanceText", "displayText"),
        "WalletBadge balance to unmask live",
    )
    gui.click("activityTabButton")
    gui.wait_for_property("activityDetailsPage", "visible", True, timeout_ms=15000)
    wait_until(
        lambda: sentinel_btc in gui.get_property("transactionSummaryAmount", "displayText"),
        "TransactionDetail summary amount to unmask live",
    )
    rendered_detail = gui.text_locations(sentinel_btc, rendered_only=True)
    assert rendered_detail, \
        f"Expected TransactionDetail amounts to unmask when Hide amounts is disabled; rendered_locations={rendered_detail}"
    checkpoint("disabling Hide amounts unmasks values live")
    stop_gui_checked(harness)


if __name__ == "__main__":
    raise SystemExit(run_scenarios('Wallet Activity and native export process journey', [
        wallet_scenario("request-receipt-restart-and-dialog", 5, receive_smoke),
        wallet_scenario("typed-current-receipt-reorg-restart", 5, typed_receipt_restart),
        wallet_scenario("hide-amounts-privacy-mask", 5, hide_amounts_privacy_mask),
    ]))
