# Copyright (c) 2026 The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""The scenes and stops qml_tour.py walks: one stop per screen or state.

A scene starts a GUI with the fixture its stops need. A stop's go() navigates
from wherever the previous stop left the app, using what a user would click;
leave() closes what a popup or a pushed page left open, so the next stop
starts from the scene's usual state. expect names objects that must be
visible before the screenshot. Add a stop when a user-facing screen or state
is added.
"""

from dataclasses import dataclass, field
from fnmatch import fnmatchcase
import json
from pathlib import Path
import re
import time
from typing import Callable, Optional

from qml_driver import QmlDriverError


def nothing(session):
    pass


@dataclass(frozen=True)
class Stop:
    id: str
    area: str
    title: str
    go: Callable
    expect: tuple = ()
    leave: Callable = nothing
    # Post-settle invariant check executed before leave() while the screenshot state is active.
    check: Callable = nothing
    # Locations ("objectName/Class" globs) whose cut-off text is intended.
    allowed_truncation: tuple = field(default_factory=tuple)
    # Locations ("objectName/Class" globs) whose layout issue is intended.
    allowed_layout_issues: tuple = field(default_factory=tuple)
    # Substrings of stderr lines this stop causes on purpose.
    expected_warnings: tuple = field(default_factory=tuple)
    # The GUI exits or stops answering after this stop; the scene ends.
    ends_process: bool = False
    # The screen is mostly empty by design, so a near-uniform screenshot is fine.
    sparse: bool = False

    def allows_truncation(self, text):
        if ELIDED_BY_DESIGN.match(text["text"].replace(" ", "")):
            return True
        return any(fnmatchcase(text["location"], pattern) for pattern in self.allowed_truncation + COMMON_TRUNCATION)

    def allows_layout_issue(self, issue):
        return any(fnmatchcase(issue["location"], pattern) for pattern in self.allowed_layout_issues)


@dataclass(frozen=True)
class Scene:
    name: str
    title: str
    build: Callable                 # starts the GUI and prepares the fixture
    restart: Callable               # starts the GUI again after a failed stop
    stops: list
    gui_args: tuple = ()
    # "ui": appearance is changed through Display settings after the build;
    # "seeded": written before the GUI starts, for scenes without those settings.
    appearance: str = "ui"
    window: str = "appWindow"
    exits_with_error: bool = False
    requires: Optional[Callable] = None   # returns why the scene cannot run, or None


# Addresses, keys, txids and long wallet names in the top bar elide by design.
COMMON_TRUNCATION = (
    "*Address*", "*address*", "*Txid*", "*txid*", "*Key*", "*key*", "*Descriptor*", "*descriptor*",
    "walletBadge/*",
)
ELIDED_BY_DESIGN = re.compile(r"^((bc|tb|bcrt)1[02-9ac-hj-np-z]{11,}|[13mn2][1-9A-HJ-NP-Za-km-z]{25,40}|[0-9a-f]{64}"
                              r"|[xtyzuv]pub[1-9A-HJ-NP-Za-km-z]{100,})$")
# Core's ThreadSafeMessageBox flags: a modal warning with an OK button.
RUNTIME_WARNING = 0x10000401
RUNTIME_OK = 0x400
WALLET_PASSWORD = "tour password"


# --- Navigation helpers ---------------------------------------------------

def wait_until(session, predicate, description, timeout=30):
    session.wait_until(predicate, description, timeout)


def select_wallet(session, name):
    from qml_smoke_lib import select_wallet as select
    select(session.gui, name)


def visible(session, name):
    gui = session.gui
    try:
        return ("/" in name or gui.object_exists(name)) and gui.get_property(name, "visible") is True
    except QmlDriverError:
        return False


def close_popup(session, name):
    """Dismiss a popup as Escape does: an alert answers with its cancel action,
    so a result it shows is acknowledged; other popups just close."""
    gui = session.gui
    try:
        if gui.get_property(name, "opened"):
            try:
                gui.invoke(name, "cancel")
            except QmlDriverError as error:
                if "Object not found" in str(error):
                    raise
                gui.invoke(name, "close")
        gui.wait_for_property(name, "visible", False, timeout_ms=5000)
    except QmlDriverError as error:
        if "Object not found" not in str(error):
            raise


def closes(*names):
    def leave(session):
        for name in names:
            close_popup(session, name)
    return leave


def show_tab(session, tab, page=None):
    gui = session.gui
    # A popup that is still closing can take the first click.
    for attempt in range(3):
        try:
            gui.click(tab)
            break
        except QmlDriverError as error:
            if attempt == 2 or "did not trigger" not in str(error):
                raise
            gui.settle()
            time.sleep(0.3)
    gui.wait_for_property(tab, "checked", True)
    if page:
        gui.wait_for_page(page, timeout_ms=10000)
    gui.settle()


def open_settings(session, section, button="desktopWalletSettingsTabButton"):
    gui = session.gui
    if button == "desktopWalletSettingsTabButton":
        show_tab(session, button)
    else:
        gui.click(button)
        gui.wait_for_page("settingsView", timeout_ms=10000)
    gui.click(f"settingsSidebar_{section}")
    gui.settle()


def close_settings(session):
    # Without a wallet there is no Activity tab, and settings stay open.
    if visible(session, "activityTabButton"):
        show_tab(session, "activityTabButton")


def type_into(session, field_name, text):
    """Focus a field before changing its text, as typing does: some text
    areas only treat changes made while focused as the user's edits."""
    session.gui.invoke(field_name, "forceActiveFocus")
    session.gui.set_text(field_name, text)


def reset_wallet_settings(session):
    """Return the wallet settings stack to its root after a pushed page."""
    session.gui.invoke("walletSettingsStack", "resetToRoot")
    session.gui.settle()


def reset_settings_section(section):
    def leave(session):
        session.gui.invoke("settingsPageContainer", "resetSection", [section])
        session.gui.settle()
    return leave


def search_activity(session, text):
    gui = session.gui
    show_tab(session, "activityTabButton")
    gui.set_text("activitySearchField", text)
    gui.wait_for_property("activityFilterProxyModel", "count", 1, timeout_ms=30000)


def clear_activity_search(session):
    session.gui.set_text("activitySearchField", "")
    show_tab(session, "activityTabButton")


def open_activity_row(session, text):
    gui = session.gui
    search_activity(session, text)

    click_first_row(session, "activityListView", "activityRowOpenButton")
    gui.wait_for_page("activityDetailsPage", timeout_ms=10000)
    gui.wait_for_property("activityDetailsPage", "detailsLoading", False, timeout_ms=30000)


def click_first_row(session, view, child):
    """Click the first row of a list once its delegate exists."""
    def clicked():
        try:
            session.gui.click_list_item(view, 0, child)
            return True
        except QmlDriverError as error:
            if "List item not found" not in str(error):
                raise
            return False
    wait_until(session, clicked, f"the first row of {view}", timeout=15)


def leave_activity_details(session):
    gui = session.gui
    for popup in ("transactionDetailMoreMenu", "transactionEntryPopup", "speedUpOverlay", "speedUpCompletePopup"):
        close_popup(session, popup)
    if visible(session, "activityDetailsBackButton"):
        gui.click("activityDetailsBackButton")
    # The details page is destroyed once the stack pops it.
    wait_until(session, lambda: not gui.object_exists("activityDetailsPage"), "the details page to close", timeout=10)
    clear_activity_search(session)


def click_menu_item(session, menu_item):
    session.gui.wait_for_property(menu_item, "visible", True)
    session.gui.click(menu_item)


# --- Per-stop invariant checks --------------------------------------------

def assert_no_text(gui, needle, context):
    locations = gui.text_locations(needle)
    assert not locations, f"Unexpected {needle!r} on {context}: {locations}"


def assert_at_top(gui, name, prop="contentItem.contentY"):
    scroll_y = gui.get_property(name, prop)
    assert scroll_y <= 1.0, f"Expected {name}.{prop} <= 1.0, got {scroll_y}"


def assert_distinct_flow_colors(gui, context):
    first = gui.get_property("sendReviewAllOutputsNode_0", "accentColor")
    second = gui.get_property("sendReviewAllOutputsNode_1", "accentColor")
    assert isinstance(first, str) and first.startswith("#"), f"Unexpected Node_0 accentColor on {context}: {first!r}"
    assert isinstance(second, str) and second.startswith("#"), f"Unexpected Node_1 accentColor on {context}: {second!r}"
    assert first != second, f"Expected distinct flow node accentColors on {context}, both were {first!r}"


def check_onboarding_storage_settings(session):
    gui = session.gui
    prune_text = gui.get_property("pruneTargetInput", "text")
    assert prune_text == "", f"Expected unpruned pruneTargetInput text to be empty, got {prune_text!r}"
    close_rect = gui.get_scene_rect("onboardingStorageSettingsPopup/onboardingStorageSettingsCloseButton")
    header_rect = gui.get_scene_rect("storageSettingsPage/settingsPageHeader")
    delta = abs(close_rect["centerY"] - header_rect["centerY"])
    assert delta <= 6.0, f"Expected onboarding close button aligned with header (<= 6px), got {delta:.1f}px"


def check_peer_details(session):
    if session.variant.name == "rtl":
        locations = session.gui.text_locations("\u2066#")
        assert locations, "Expected bidi-isolated '\u2066#' in RTL peer heading"


def check_peer_relay(session):
    gui = session.gui
    assert_no_text(gui, "Starting block", "node/peer-relay")
    high_bw = gui.get_property("peerDetails", "details.highBandwidth")
    assert high_bw in ("To", "From", "To/From", "No"), f"Unexpected details.highBandwidth: {high_bw!r}"


def check_activity(session):
    assert_no_text(session.gui, "₿", "wallet/activity")


def check_transaction_details(session):
    if session.variant.name == "rtl":
        amount = session.gui.get_scene_rect("transactionSummaryAmount")
        unit = session.gui.get_scene_rect("transactionSummaryUnit")
        assert amount["x"] < unit["x"], f"Expected amount left of unit in RTL, got {amount['x']} vs {unit['x']}"


def check_receive(session):
    if session.variant.name == "rtl":
        assert_no_text(session.gui, "Recipient name", "wallet/receive")
        assert_no_text(session.gui, "Public message", "wallet/receive")


def check_request_unsaved_close(session):
    enabled = session.gui.get_property("receiveSaveCloseButton", "enabled")
    assert enabled is True, f"Expected receiveSaveCloseButton.enabled to be True, got {enabled!r}"


def check_review_layout(session, *, check_top=False, check_colors=False, context="send review"):
    gui = session.gui
    if check_top:
        assert_at_top(gui, "sendTransactionReviewScrollView")
    scroll_rect = gui.get_scene_rect("sendTransactionReviewScrollView")
    header_rect = gui.get_scene_rect("sendTransactionReviewHeader")
    assert scroll_rect["y"] >= header_rect["bottom"] - 1.0, (
        f"Expected review scroll view ({scroll_rect['y']}) below header ({header_rect['bottom']}) on {context}"
    )
    assert_no_text(gui, "Unknown amount", context)
    if check_colors:
        assert_distinct_flow_colors(gui, context)


def check_wallet_coins(session):
    details = session.gui.get_scene_rect("coinSelectionItem_0/coinDetailsColumn")
    trailing = session.gui.get_scene_rect("coinSelectionItem_0/coinTrailingRow")
    if session.variant.name == "rtl":
        gap = details["x"] - trailing["right"]
    else:
        gap = trailing["x"] - details["right"]
    assert gap >= 6.0, f"Expected >= 6px gap between coin details and trailing row, got {gap:.1f}px"


def check_password_visible(session):
    error_text = session.gui.get_property("walletPasswordConfirmEntry", "errorText")
    assert bool(error_text), f"Expected non-empty walletPasswordConfirmEntry.errorText, got {error_text!r}"


def check_add_wallet_create(session):
    gui = session.gui
    if session.variant.name in ("default", "light", "rtl"):
        toggle = gui.get_scene_rect("createWalletPasswordConfirmToggle")
        scroll = gui.get_scene_rect("onboardingScrollView")
        assert toggle["bottom"] <= scroll["bottom"] + 2.0, (
            f"Expected password confirm toggle ({toggle['bottom']}) within viewport ({scroll['bottom']})"
        )
    else:
        content_height = gui.get_property("onboardingScrollView", "contentHeight")
        view_height = gui.get_property("onboardingScrollView", "height")
        assert content_height > view_height, (
            f"Expected scrollable onboardingScrollView on {session.variant.name}: "
            f"contentHeight={content_height}, height={view_height}"
        )


def check_add_wallet_watch_only(session):
    # At the minimum 760x625 window height, OnboardingView scrolls to keep the
    # focused descriptor field visible; larger viewports fit the top of the form.
    if session.variant.name != "minimum":
        assert_at_top(session.gui, "onboardingScrollView")


def check_add_wallet_import_error(session):
    gui = session.gui
    close_visible = gui.get_property("onboardingCloseButton", "visible")
    assert close_visible is True, f"Expected onboardingCloseButton visible, got {close_visible!r}"
    help_visible = gui.get_property("importWalletErrorHelpText", "visible")
    assert help_visible is False, f"Expected duplicate importWalletErrorHelpText hidden, got {help_visible!r}"


def check_settings_display(session):
    expected = 0 if session.variant.theme == "light" else 1
    actual = session.gui.get_property("displayThemePicker", "currentIndex")
    assert actual == expected, f"Expected displayThemePicker.currentIndex == {expected}, got {actual!r}"


def check_settings_rpc_console(session):
    gui = session.gui
    assert_at_top(gui, "rpcConsoleSettingsPage", "scrollArea.contentY")
    banner = gui.get_scene_rect("rpcConsoleWarningBanner")
    scroll = gui.get_scene_rect("rpcConsoleSettingsPage/settingsPageScrollView")
    assert banner["y"] >= scroll["y"] - 1.0, (
        f"Expected RPC console warning banner ({banner['y']}) below scroll top ({scroll['y']})"
    )


def check_settings_about(session):
    link = str(session.gui.get_property("aboutVersionRow", "link"))
    assert link.startswith("https://bitcoincore.org/"), f"Unexpected aboutVersionRow.link: {link!r}"


def check_no_wallet_payment_request(session):
    bar_visible = session.gui.get_property("desktopRequestsBar", "visible")
    assert bar_visible is False, f"Expected desktopRequestsBar hidden while review modal is open, got {bar_visible!r}"


def check_node_only_settings(session):
    gui = session.gui
    for row in ("displayHideAmountsRow", "displayUnitRow", "displayTransactionUrlsRow"):
        shown = gui.get_property(row, "visible")
        assert shown is False, f"Expected {row} hidden in node-only mode, got {shown!r}"


def check_signer_wallet_created(session):
    gui = session.gui
    no_wallet = gui.get_property("walletBadge", "noWalletLoaded")
    assert no_wallet is True, f"Expected walletBadge.noWalletLoaded True before Done, got {no_wallet!r}"
    unavailable_visible = gui.get_property("walletBadgeBalanceUnavailable", "visible")
    assert unavailable_visible is False, (
        f"Expected walletBadgeBalanceUnavailable hidden before Done, got {unavailable_visible!r}"
    )


def check_signer_send_approved(session):
    gui = session.gui
    ready = gui.get_property("sendTransactionReviewPage", "detailsReady")
    assert ready is True, f"Expected sendTransactionReviewPage.detailsReady True, got {ready!r}"
    assert_no_text(gui, "Unknown amount", "external-signer/send-approved")
    unknown_visible = gui.get_property("sendTransactionReviewPage/transactionFlowUnknownNotice", "visible")
    assert unknown_visible is False, (
        f"Expected transactionFlowUnknownNotice hidden on external-signer/send-approved, got {unknown_visible!r}"
    )
    assert_distinct_flow_colors(gui, "external-signer/send-approved")


# --- Onboarding (before the node starts) ---------------------------------

ONBOARDING_PAGES = [
    ("cover", "Welcome", "onboardingCover", "onboardingCoverButton"),
    ("strengthen", "Strengthen the network", "onboardingStrengthen", "onboardingStrengthenButton"),
    ("blockchain", "About the blockchain", "onboardingBlockchain", "onboardingBlockchainButton"),
    ("block-clock", "The block clock", "onboardingBlockclock", "onboardingBlockclockButton"),
    ("storage-location", "Storage location", "onboardingStorageLocation", "onboardingStorageLocationButton"),
    ("storage-amount", "Storage amount", "onboardingStorageAmount", "onboardingStorageAmountButton"),
    ("connection", "Connection", "onboardingConnection", "onboardingConnectionButton"),
]


def onboarding_page(position):
    page = ONBOARDING_PAGES[position][2]

    def go(session):
        gui = session.gui
        if position > 0 and not visible(session, page):
            previous = ONBOARDING_PAGES[position - 1][3]
            gui.wait_for_property(previous, "enabled", True, timeout_ms=5000)
            gui.click(previous)
        gui.wait_for_page(page, timeout_ms=10000)
    return go


def onboarding_popup(position, button, popup):
    def go(session):
        onboarding_page(position)(session)
        session.gui.click(button)
        session.gui.wait_for_property(popup, "opened", True)
    return go


def go_locked_datadir(session):
    """Another process holds the data directory, so the node cannot start."""
    import fcntl
    onboarding_page(len(ONBOARDING_PAGES) - 1)(session)
    network = Path(session.harness.gui_datadir) / "regtest"
    network.mkdir(parents=True, exist_ok=True)
    lock = (network / ".lock").open("a+")
    fcntl.lockf(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    session.data.setdefault("cleanups", []).append(lock.close)
    session.gui.wait_for_property("onboardingConnectionButton", "enabled", True)
    session.gui.click("onboardingConnectionButton")
    session.gui.wait_for_property("preInitStartupErrorPopup", "visible", True, timeout_ms=30000)


def build_onboarding(session):
    session.launch(start_onboarded=False, reset_gui_settings=True)
    session.gui.wait_for_page("onboardingCover", timeout_ms=30000)


ONBOARDING_POPUPS = {
    "cover": Stop("about", "onboarding", "About Bitcoin Core", onboarding_popup(0, "onboardingCoverInfoButton",
                  "onboardingAboutPopup"), ("onboardingAboutPopup",), leave=closes("onboardingAboutPopup")),
    "storage-amount": Stop("storage-settings", "onboarding", "Storage settings", onboarding_popup(5, "onboardingStorageSettingsButton",
                           "onboardingStorageSettingsPopup"), ("onboardingStorageSettingsPopup",),
                           leave=closes("onboardingStorageSettingsPopup"), check=check_onboarding_storage_settings),
    "connection": Stop("connection-settings", "onboarding", "Network settings", onboarding_popup(6, "connectionSettingsButton",
                       "onboardingConnectionSettingsPopup"), ("onboardingConnectionSettingsPopup",)),
}
ONBOARDING_PROXY = Stop("proxy", "onboarding", "Proxy settings", lambda s: (s.gui.click("proxySettingsRow"),
                        s.gui.wait_for_page("proxySettingsPage", timeout_ms=10000)), ("proxySettingsPage",),
                        leave=closes("onboardingConnectionSettingsPopup"))
ONBOARDING = [stop for position, (stop_id, title, page, _) in enumerate(ONBOARDING_PAGES)
              for stop in [Stop(stop_id, "onboarding", title, onboarding_page(position), (page,))]
              + ([ONBOARDING_POPUPS[stop_id]] if stop_id in ONBOARDING_POPUPS else [])] + [
    ONBOARDING_PROXY,
    Stop("locked-datadir", "onboarding", "Data directory in use", go_locked_datadir, ("preInitStartupErrorPopup",),
         expected_warnings=("",), ends_process=True),
]


# --- Main wallet scene ------------------------------------------------------

def build_wallet(session):
    """A wallet with history, an encrypted wallet, a second node and the
    files the route opens."""
    harness = session.harness
    harness.start_source_node(extra_args=["-listen=1", "-bind=127.0.0.1"])
    start_extra_peer(session)
    session.rpc("createwallet", {"wallet_name": "Merchant"}, node="source")
    session.launch()
    session.gui.wait_for_property("walletBadge", "loading", False, timeout_ms=30000)
    session.rpc("createwallet", {"wallet_name": "Vault", "passphrase": WALLET_PASSWORD})
    session.rpc("createwallet", {"wallet_name": "Everyday"})
    select_wallet(session, "Everyday")
    everyday = session.rpc("getnewaddress", ["Mining"], wallet="Everyday")
    session.rpc("generatetoaddress", [110, everyday])
    connect_peer(session)
    session.wait_until(lambda: session.rpc("getblockcount", node="source") == 110, "the second node to sync")
    merchant = session.rpc("getnewaddress", wallet="Merchant", node="source")
    session.rpc("generatetoaddress", [101, merchant], node="source")
    session.wait_until(lambda: session.rpc("getblockcount") == 211, "the GUI node to sync")
    # Payments both ways, with labels, then a confirmation.
    for amount, label in ((0.75, "Coffee shop refund"), (2.5, "Salary"), (0.125, "Shared dinner")):
        address = session.rpc("getnewaddress", [label], wallet="Everyday")
        session.rpc("sendtoaddress", [address, amount], wallet="Merchant", node="source")
    for amount in (0.4, 1.2):
        address = session.rpc("getnewaddress", wallet="Merchant", node="source")
        session.rpc("sendtoaddress", [address, amount], wallet="Everyday")
    vault = session.rpc("getnewaddress", ["Savings"], wallet="Vault")
    session.rpc("sendtoaddress", [vault, 3], wallet="Merchant", node="source")
    session.wait_until(lambda: len(session.rpc("getrawmempool", node="source")) == 6, "the payments to relay")
    session.rpc("generatetoaddress", [1, merchant], node="source")
    session.wait_until(lambda: session.rpc("getblockcount") == 212, "the confirmation to reach the GUI node")
    # A newly mined payment that is not spendable yet.
    session.rpc("generatetoaddress", [1, everyday])
    session.wait_until(lambda: session.rpc("getblockcount", node="source") == 213, "the new block to relay")
    # Unconfirmed payments that can be sped up, from each wallet.
    session.data["unconfirmed_txid"] = session.rpc("sendtoaddress", [session.rpc("getnewaddress", wallet="Merchant", node="source"),
                                                                   0.05], wallet="Everyday")
    session.rpc("walletpassphrase", [WALLET_PASSWORD, 10], wallet="Vault")
    session.data["vault_unconfirmed_txid"] = session.rpc("sendtoaddress", [session.rpc("getnewaddress", wallet="Merchant", node="source"),
                                                                         0.2], wallet="Vault")
    session.rpc("walletlock", wallet="Vault")
    immature = [entry for entry in session.rpc("listtransactions", ["*", 200], wallet="Everyday") if entry["category"] == "immature"]
    session.data["immature_txid"] = immature[-1]["txid"]
    tmp = Path(harness.tmpdir)
    # An unsigned PSBT for the import review.
    psbt_to = session.rpc("getnewaddress", wallet="Merchant", node="source")
    session.data["psbt_recipient"] = psbt_to
    funded = session.rpc("walletcreatefundedpsbt", [[], [{psbt_to: 0.3}]], wallet="Everyday")
    (tmp / "tour-import.psbt").write_text(funded["psbt"], encoding="utf8")
    session.data["psbt_path"] = str(tmp / "tour-import.psbt")
    # Pre-existing files so SaveConfirmationPopup opens deterministically.
    (tmp / "tour-existing.psbt").write_text("existing\n", encoding="utf8")
    session.data["existing_psbt_path"] = str(tmp / "tour-existing.psbt")
    (tmp / "tour-existing.bak").write_text("existing\n", encoding="utf8")
    session.data["existing_backup_path"] = str(tmp / "tour-existing.bak")
    # A PSBT whose transaction the wallet already has.
    known = session.rpc("walletcreatefundedpsbt", [[], [{psbt_to: 0.01}]], wallet="Everyday")
    signed = session.rpc("walletprocesspsbt", [known["psbt"]], wallet="Everyday")
    session.rpc("sendrawtransaction", [session.rpc("finalizepsbt", [signed["psbt"]])["hex"]])
    (tmp / "tour-known.psbt").write_text(signed["psbt"], encoding="utf8")
    session.data["known_psbt_path"] = str(tmp / "tour-known.psbt")
    (tmp / "tour-not-a.psbt").write_text("This is not a PSBT.\n", encoding="utf8")
    session.data["bad_psbt_path"] = str(tmp / "tour-not-a.psbt")
    # A wallet backup made on the other node, and a file that is not one.
    session.rpc("createwallet", {"wallet_name": "Holiday"}, node="source")
    session.rpc("backupwallet", [str(tmp / "Holiday.dat")], wallet="Holiday", node="source")
    session.data["backup_path"] = str(tmp / "Holiday.dat")
    (tmp / "Notes.dat").write_text("Not a wallet.\n", encoding="utf8")
    session.data["bad_backup_path"] = str(tmp / "Notes.dat")
    session.rpc("setban", ["192.0.2.1", "add", 86400])
    # An address handed out but not paid yet, for the address list, plus a P2PKH address for message signing.
    session.rpc("getnewaddress", ["Shop till"], wallet="Everyday")
    session.data["legacy_address"] = session.rpc("getnewaddress", ["Sign test", "legacy"], wallet="Everyday")
    session.data["merchant_address"] = session.rpc("getnewaddress", ["Merchant"], wallet="Merchant", node="source")
    session.data["second_recipient"] = session.rpc("getnewaddress", ["Second"], wallet="Merchant", node="source")
    session.data["merchant_descriptors"] = json.dumps(session.rpc("listdescriptors", wallet="Merchant", node="source"))
    session.data["export_path"] = str(tmp / "activity.csv")
    session.gui.settle()


def start_extra_peer(session):
    """Run a second lightweight node so the Peers list exercises multiple rows."""
    import signal
    import subprocess
    from qml_wallet_test_lib import find_bitcoind, pick_unused_port, rpc_call, wait_for_rpc, write_datadir

    harness = session.harness
    datadir = str(Path(harness.tmpdir) / "peer2_node")
    rpc_port = pick_unused_port()
    p2p_port = pick_unused_port()
    write_datadir(datadir, rpc_port, p2p_port)
    process = subprocess.Popen(
        [find_bitcoind(), f"-datadir={datadir}", "-disablewallet", "-listen=1", "-bind=127.0.0.1"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )

    def stop_peer():
        if process.poll() is None:
            try:
                rpc_call(rpc_port, "stop")
            except Exception:
                process.send_signal(signal.SIGTERM)
            try:
                process.wait(timeout=20)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()

    session.data.setdefault("cleanups", []).append(stop_peer)
    wait_for_rpc(rpc_port)
    session.data["peer2_p2p_port"] = p2p_port


def connect_peer(session):
    session.rpc("addnode", [f"127.0.0.1:{session.harness.source_p2p_port}", "onetry"])
    if "peer2_p2p_port" in session.data:
        session.rpc("addnode", [f"127.0.0.1:{session.data['peer2_p2p_port']}", "onetry"])
    expected = 2 if "peer2_p2p_port" in session.data else 1
    session.wait_until(lambda: len(session.rpc("getpeerinfo")) >= expected, "the peer nodes to connect")


def restart_wallet(session):
    session.launch()
    session.gui.wait_for_property("walletBadge", "loading", False, timeout_ms=30000)
    connect_peer(session)
    select_wallet(session, "Everyday")


# Node

def go_block_clock(session):
    show_tab(session, "blockClockTabButton", "blockClock")


def go_node_details(session):
    go_block_clock(session)
    session.gui.click("nodeInformationButton")
    session.gui.wait_for_property("nodeInformationPopup", "opened", True)


def go_node_warnings(session):
    go_block_clock(session)
    if visible(session, "nodeWarningsButton"):
        session.gui.click("nodeWarningsButton")
    else:
        # Without a warning the button is hidden; open the list as it would.
        session.gui.invoke("nodeWarningsPopup", "open")
    session.gui.wait_for_property("nodeWarningsPopup", "opened", True)


def go_runtime_dialog(session):
    session.gui.show_runtime_dialog("Disk space for the block directory may not accommodate the block files.", RUNTIME_WARNING)
    session.gui.wait_for_property("nodeRuntimeDialog", "opened", True)


def leave_runtime_dialog(session):
    session.gui.answer_runtime_dialog(RUNTIME_OK)
    # The answered dialog is destroyed.
    wait_until(session, lambda: not visible(session, "nodeRuntimeDialog"), "the dialog to close", timeout=10)


def go_peers(session):
    show_tab(session, "peersTabButton", "peers")
    session.data["peer"] = session.rpc("getpeerinfo")[0]["id"]
    session.gui.wait_for_object(f"peerListItem_{session.data['peer']}", timeout_ms=15000)
    session.gui.settle()


def peers_menu(button, menu):
    def go(session):
        go_peers(session)
        session.gui.click(button)
        session.gui.wait_for_property(menu, "opened", True)
    return go


def go_peer_row_menu(session):
    go_peers(session)
    session.gui.context_click(f"peerListItem_{session.data['peer']}")
    session.gui.wait_for_property("peerRowActionsMenu", "opened", True)


def go_peer_details(session):
    go_peers(session)
    session.gui.click(f"peerListItem_{session.data['peer']}")
    session.gui.wait_for_page("peerDetails", timeout_ms=10000)


def go_peer_section(index, section_name):
    def go(session):
        if not visible(session, "peerDetails"):
            go_peer_details(session)
        session.gui.click(f"peerDetailsSectionsOption_{index}")
        session.gui.wait_for_property(section_name, "visible", True, timeout_ms=10000)
    return go


def leave_peer_sections(session):
    if visible(session, "peerDetails"):
        session.gui.click("peerDetailsSectionsOption_0")
        session.gui.settle()


def go_peer_actions(session):
    if not visible(session, "peerDetails"):
        go_peer_details(session)
    session.gui.click("peerActionsButton")
    session.gui.wait_for_property("peerActionsMenu", "opened", True)


def go_peer_disconnect(session):
    go_peer_actions(session)
    click_menu_item(session, "peerDisconnectButton")
    session.gui.wait_for_property("disconnectConfirmationPopup", "opened", True)


def go_peer_ban(session):
    go_peer_actions(session)
    click_menu_item(session, "peerBanDuration_3600")
    session.gui.wait_for_property("banConfirmationPopup", "opened", True)


def go_banned_peers(session):
    go_peers(session)
    session.gui.click("viewBannedPeersButton")
    session.gui.wait_for_property("bannedPeersPopup", "opened", True)


# Wallet

def go_wallet_select(session):
    from qml_wallet_test_lib import open_wallet_selector
    open_wallet_selector(session.gui)


def go_wallet_actions(session):
    go_wallet_select(session)
    session.gui.wait_for_property("walletSelectList", "moving", False)
    session.gui.click("walletSelectActions_Everyday")
    session.gui.wait_for_property("walletSelectActionsMenu_Everyday", "opened", True)


def go_close_confirmation(session):
    go_wallet_actions(session)
    click_menu_item(session, "walletSelectClose_Everyday")
    session.gui.wait_for_property("walletCloseConfirmationPopup", "opened", True)


def go_activity(session):
    show_tab(session, "activityTabButton")
    session.gui.wait_for_property("activityFilterProxyModel", "count", lambda count: count >= 5, timeout_ms=30000)


def activity_popup(button, popup):
    def go(session):
        go_activity(session)
        session.gui.click(button)
        session.gui.wait_for_property(popup, "opened", True)
    return go


def go_activity_date_calendar(session):
    if not visible(session, "activityDateFilterPopup"):
        activity_popup("activityDateFilterButton", "activityDateFilterPopup")(session)
    session.gui.click("activityDateCustomRange")
    session.gui.wait_for_property("activityCalendar", "visible", True, timeout_ms=10000)


def go_activity_row_menu(session):
    go_activity(session)
    session.gui.context_click("activityListView", 0, "activityRowOpenButton")
    session.gui.wait_for_property("activityRowContextMenu", "opened", True)


def go_activity_export(session):
    gui = session.gui
    go_activity(session)
    gui.set_text("activityExportPathField", session.data["export_path"])
    gui.click("activityMoreButton")
    click_menu_item(session, "activityExportButton")
    wait_until(session, lambda: visible(session, "activityExportResultPopup") or visible(session, "activityCsvDestinationConfirmation"),
               "the export to finish")
    if visible(session, "activityCsvDestinationConfirmation"):
        gui.click("activityCsvDestinationConfirmButton")
    gui.wait_for_property("activityExportResultPopup", "opened", True, timeout_ms=30000)


def go_activity_search(session):
    search_activity(session, "Salary")


def go_transaction_details(session):
    open_activity_row(session, "Salary")


def go_transaction_menu(session):
    if not visible(session, "activityDetailsPage"):
        go_transaction_details(session)
    session.gui.click("transactionDetailMoreButton")
    session.gui.wait_for_property("transactionDetailMoreMenu", "opened", True)


def go_transaction_expanded(session):
    close_popup(session, "transactionDetailMoreMenu")
    if not visible(session, "activityDetailsPage"):
        go_transaction_details(session)
    session.gui.click("transactionDetailsToggle")
    session.gui.wait_for_property("transactionAllOutputs", "visible", True)


def go_transaction_entry(session):
    if not visible(session, "transactionAllOutputs"):
        go_transaction_expanded(session)
    session.gui.click("transactionAllOutputsEntry_0")
    session.gui.wait_for_property("transactionEntryPopup", "opened", True)


def go_immature(session):
    open_activity_row(session, session.data["immature_txid"])


def go_speed_up(session):
    open_activity_row(session, session.data["unconfirmed_txid"])
    session.gui.click("speedUpBannerPrimaryButton")
    session.gui.wait_for_property("speedUpOverlay", "opened", True)
    session.gui.wait_for_property("updateTransactionButton", "enabled", True, timeout_ms=30000)


def go_speed_up_complete(session):
    if not visible(session, "speedUpOverlay"):
        go_speed_up(session)
    session.gui.click("updateTransactionButton")
    session.gui.wait_for_property("speedUpCompletePopup", "opened", True, timeout_ms=30000)


def go_replaced(session):
    open_activity_row(session, session.data["unconfirmed_txid"])
    session.gui.wait_for_property("replacedBanner", "visible", True, timeout_ms=30000)


def go_receive(session):
    show_tab(session, "receiveTabButton", "receivePage")
    session.gui.wait_for_property("receivePage", "receive.editor.available", True, timeout_ms=30000)


def receive_menu(button, menu):
    def go(session):
        go_receive(session)
        session.gui.click(button)
        session.gui.wait_for_property(menu, "opened", True)
    return go


def go_receive_filled(session):
    from qml_smoke_lib import edit_request_field
    go_receive(session)
    for field_name, value in (("amount", "0.015"), ("label", "Invoice 42"), ("message", "Thanks for the order"),
                              ("note", "Paid by bank transfer before")):
        edit_request_field(session.gui, field_name, value)


def go_request_saved(session):
    gui = session.gui
    gui.wait_for_property("receiveSaveRequestButton", "enabled", True)
    gui.click("receiveSaveRequestButton")
    gui.wait_for_property("paymentRequestModal", "opened", True)
    gui.wait_for_property("paymentRequestModal", "openedEditor.busy", False, timeout_ms=30000)
    session.data["saved_request_address"] = gui.get_property("paymentRequestModal/receiveEditorAddressText", "text")
    session.data["saved_request_id"] = gui.get_property("paymentRequestModal", "openedEditor.requestId")


def go_request_menu(session):
    session.gui.click("paymentRequestMoreButton")
    session.gui.wait_for_property("paymentRequestMoreMenu", "opened", True)


def go_request_qr_menu(session):
    close_popup(session, "paymentRequestMoreMenu")
    session.gui.context_click("savedRequestQrImage")
    session.gui.wait_for_property("savedRequestQrContextMenu", "opened", True)


def go_request_edited(session):
    if visible(session, "savedRequestQrContextMenu"):
        close_popup(session, "savedRequestQrContextMenu")
    if visible(session, "paymentRequestMoreMenu"):
        close_popup(session, "paymentRequestMoreMenu")
    if not visible(session, "paymentRequestModal"):
        go_receive_filled(session)
        go_request_saved(session)
    type_into(session, "paymentRequestModal/receivePublicLabelInput", "Invoice 42 updated")
    session.gui.wait_for_property("savedRequestUnappliedEdits", "visible", True, timeout_ms=10000)


def check_request_edited(session):
    gui = session.gui
    assert gui.get_property("paymentRequestModal/savedRequestQrImage", "visible") is False, (
        "Expected QR hidden while public edits are pending"
    )
    assert gui.get_property("paymentRequestModal/savedRequestUnappliedEdits", "visible") is True, (
        "Expected unapplied edits banner visible"
    )


def go_request_unsaved_close(session):
    if visible(session, "savedRequestQrContextMenu"):
        close_popup(session, "savedRequestQrContextMenu")
    if not visible(session, "paymentRequestModal"):
        go_receive_filled(session)
        go_request_saved(session)
    session.gui.set_text("paymentRequestModal/receivePrivateNoteInput", "Unsaved tour note")
    session.gui.click("savedRequestCloseButton")
    session.gui.wait_for_property("receiveDiscardCloseButton", "visible", True, timeout_ms=10000)


def leave_request_unsaved_close(session):
    if visible(session, "receiveDiscardCloseButton"):
        session.gui.click("receiveDiscardCloseButton")
    session.gui.wait_for_property("paymentRequestModal", "visible", False, timeout_ms=10000)


def go_request_in_activity(session):
    search_activity(session, "Invoice 42")


def go_request_row_menu(session):
    go_request_in_activity(session)
    session.gui.context_click("activityListView", 0, "activityRowOpenButton")
    session.gui.wait_for_property("activityRequestContextMenu", "opened", True)


def go_request_delete_confirm(session):
    if not visible(session, "activityRequestContextMenu"):
        go_request_row_menu(session)
    click_menu_item(session, "activityDeletePaymentRequest")
    session.gui.wait_for_property("activityDeletePaymentRequestConfirmation", "opened", True, timeout_ms=10000)


def leave_request_delete_confirm(session):
    if visible(session, "deletePaymentRequestCancelButton"):
        session.gui.click("deletePaymentRequestCancelButton")
    session.gui.wait_for_property("activityDeletePaymentRequestConfirmation", "visible", False, timeout_ms=10000)
    clear_activity_search(session)


def go_request_paid(session):
    gui = session.gui
    if visible(session, "paymentRequestModal"):
        gui.click("savedRequestCloseButton")
        wait_until(
            session,
            lambda: not visible(session, "paymentRequestModal") or visible(session, "receiveDiscardCloseButton"),
            "payment request modal to close or show discard prompt",
            timeout=10,
        )
        if visible(session, "receiveDiscardCloseButton"):
            gui.click("receiveDiscardCloseButton")
        gui.wait_for_property("paymentRequestModal", "visible", False, timeout_ms=10000)
    if not session.data.get("saved_request_address"):
        go_receive_filled(session)
        go_request_saved(session)
        gui.click("savedRequestCloseButton")
        gui.wait_for_property("paymentRequestModal", "visible", False, timeout_ms=10000)
    if not session.data.get("saved_request_paid"):
        session.rpc("sendtoaddress", [session.data["saved_request_address"], 0.015], wallet="Merchant", node="source")
        target_height = session.rpc("getblockcount") + 1
        merchant = session.rpc("getnewaddress", wallet="Merchant", node="source")
        session.rpc("generatetoaddress", [1, merchant], node="source")
        wait_until(session, lambda: session.rpc("getblockcount") >= target_height, "paid request confirmation")
        session.data["saved_request_paid"] = True
    go_activity(session)
    gui.click("activityTypeFilterButton")
    gui.wait_for_property("activityTypeFilterPopup", "opened", True, timeout_ms=10000)
    gui.click("activityTypePaymentRequest")
    close_popup(session, "activityTypeFilterPopup")
    gui.set_text("activitySearchField", "Invoice 42")
    gui.wait_for_property("activityFilterProxyModel", "count", 1, timeout_ms=30000)
    click_first_row(session, "activityListView", "activityRowOpenButton")
    gui.wait_for_page("activityDetailsPage", timeout_ms=10000)
    gui.wait_for_property("activityDetailsPage", "detailsLoading", False, timeout_ms=30000)
    request_button = f"transactionFlowRequest_{session.data['saved_request_id']}"
    gui.wait_for_property(request_button, "visible", True, timeout_ms=15000)
    gui.click(request_button)
    gui.wait_for_property("transactionPaymentRequestModal", "opened", True, timeout_ms=10000)
    gui.wait_for_property("transactionPaymentRequestModal", "openedEditor.busy", False, timeout_ms=30000)
    gui.wait_for_property("transactionPaymentRequestModal/savedRequestSharingError", "visible", True, timeout_ms=30000)


def check_request_paid(session):
    gui = session.gui
    assert gui.get_property("transactionPaymentRequestModal/savedRequestQrFrame", "visible") is False, (
        "Expected QR frame hidden for paid request"
    )
    assert gui.get_property("transactionPaymentRequestModal/savedRequestSharingError", "visible") is True, (
        "Expected sharing error visible for paid request"
    )


def leave_request_paid(session):
    gui = session.gui
    close_popup(session, "transactionPaymentRequestModal")
    leave_activity_details(session)
    gui.click("activityTypeFilterButton")
    gui.wait_for_property("activityTypeFilterPopup", "opened", True, timeout_ms=10000)
    gui.click("activityTypeAll")
    close_popup(session, "activityTypeFilterPopup")


def go_send(session):
    show_tab(session, "sendTabButton", "sendPage")


def reset_send_form(session):
    if visible(session, "sendPage"):
        session.gui.invoke("sendPage", "resetSendForm")
        session.gui.settle()


def go_send_options(session):
    go_send(session)
    session.gui.click("sendOptionsButton")
    session.gui.wait_for_property("sendOptionsPopup", "opened", True)


def go_uri_import(session):
    go_send_options(session)
    session.gui.click("sendOptionsOpenPaymentRequestButton")
    session.gui.wait_for_property("sendUriImportPopup", "opened", True)
    session.gui.set_text("sendUriImportInput", f"bitcoin:{session.data['merchant_address']}?amount=0.042&label=Merchant")


def go_uri_applied(session):
    if not visible(session, "sendUriImportPopup"):
        go_uri_import(session)
    session.gui.click("sendUriImportApplyButton")
    session.gui.wait_for_property("sendPaymentRequestSection", "visible", True, timeout_ms=10000)


def go_send_validation_error(session):
    gui = session.gui
    go_send(session)
    reset_send_form(session)
    gui.set_text("sendAddressInput", "not-a-bitcoin-address")
    gui.set_text("sendAmountInput", "999999")
    gui.wait_for_property("sendAddressGroup", "errorText", lambda text: bool(text), timeout_ms=10000)
    gui.wait_for_property("sendAmountGroup", "errorText", lambda text: bool(text), timeout_ms=10000)
    gui.settle()


def go_send_multi_recipient(session):
    gui = session.gui
    go_send(session)
    reset_send_form(session)
    gui.set_text("sendAddressInput", session.data["merchant_address"])
    gui.set_text("sendAmountInput", "0.1")
    gui.wait_for_property("sendAddRecipientButton", "enabled", True, timeout_ms=10000)
    gui.click("sendAddRecipientButton")
    gui.wait_for_property("sendRecipientCard_1", "visible", True, timeout_ms=10000)
    gui.set_text("sendRecipientCard_1/sendAddressInput", session.data["second_recipient"])
    gui.set_text("sendRecipientCard_1/sendAmountInput", "0.05")
    gui.wait_for_property("sendReviewButton", "enabled", True, timeout_ms=30000)


def go_send_use_maximum(session):
    gui = session.gui
    go_send(session)
    reset_send_form(session)
    gui.set_text("sendAddressInput", session.data["merchant_address"])
    gui.wait_for_property("sendUseMaximumButton", "enabled", True, timeout_ms=10000)
    gui.click("sendUseMaximumButton")
    gui.wait_for_property("sendReviewButton", "enabled", True, timeout_ms=30000)


def go_send_sweep_alert(session):
    if not visible(session, "sendPage"):
        go_send_use_maximum(session)
    session.gui.click("sendReviewButton")
    session.gui.wait_for_property("sendReviewSweepAlert", "opened", True, timeout_ms=10000)


def leave_send_sweep_alert(session):
    if visible(session, "sendReviewSweepCancelButton"):
        session.gui.click("sendReviewSweepCancelButton")
    session.gui.wait_for_property("sendReviewSweepAlert", "visible", False, timeout_ms=10000)
    reset_send_form(session)


def go_send_filled(session):
    go_send(session)
    reset_send_form(session)
    session.gui.set_text("sendAddressInput", session.data["merchant_address"])
    session.gui.set_text("sendAmountInput", "0.2")
    session.gui.wait_for_property("sendReviewButton", "enabled", True, timeout_ms=30000)


def go_custom_fee(session):
    gui = session.gui
    go_send_filled(session)
    gui.click("feeSelectionPickerButton")
    click_menu_item(session, "feeSelectionOption3")
    gui.wait_for_property("feeSelectionCustomRateRow", "visible", True)


def leave_custom_fee(session):
    session.gui.click("feeSelectionPickerButton")
    click_menu_item(session, "feeSelectionOption1")


def go_coin_selection(session):
    gui = session.gui
    go_send_filled(session)
    gui.click("sendCoinControlPickerOption_1")
    gui.wait_for_property("sendSelectInputsButton", "visible", True)
    gui.click("sendSelectInputsButton")
    gui.wait_for_property("coinSelectionPopup", "opened", True)
    gui.wait_for_object("coinSelectionItem_0", timeout_ms=15000)
    gui.click("coinSelectionItem_0")
    gui.wait_for_property("coinSelectionDoneButton", "enabled", True, timeout_ms=10000)


def leave_coin_selection(session):
    session.gui.click("coinSelectionCancelButton")
    session.gui.wait_for_property("coinSelectionPopup", "visible", False)
    session.gui.click("sendCoinControlPickerOption_0")


def go_send_review(session):
    gui = session.gui
    go_send_filled(session)
    gui.click("sendReviewButton")
    gui.wait_for_property("transactionReviewPopup", "opened", True, timeout_ms=30000)
    gui.wait_for_page("sendTransactionReviewPage")
    gui.wait_for_property("sendTransactionReviewPage", "detailsReady", True, timeout_ms=30000)


def go_send_complete(session):
    gui = session.gui
    if not visible(session, "transactionReviewPopup"):
        go_send_review(session)
    gui.click("sendTransactionReviewSendButton")
    gui.wait_for_page("sendCompletePage", timeout_ms=30000)


def leave_send_complete(session):
    session.gui.click("sendResultDoneButton")
    session.gui.wait_for_page("sendPage")


def import_psbt(path_key, popup=None):
    def go(session):
        gui = session.gui
        go_send_options(session)
        gui.set_text("psbtImportPathField", session.data[path_key])
        gui.click("sendImportPsbtFromFileButton")
        if popup:
            gui.wait_for_property(popup, "opened", True, timeout_ms=30000)
        else:
            gui.wait_for_property("transactionReviewPopup", "opened", True, timeout_ms=30000)
            gui.wait_for_page("sendTransactionReviewPage")
            gui.wait_for_property("sendTransactionReviewPage", "detailsReady", True, timeout_ms=30000)
    return go


def go_psbt_save_confirm(session):
    gui = session.gui
    if not visible(session, "sendTransactionReviewPage"):
        import_psbt("psbt_path")(session)
    gui.set_property("sendTransactionReviewSavePsbtPathField", "text", session.data["existing_psbt_path"])
    gui.click("sendTransactionReviewSaveButton")
    gui.wait_for_property("psbtExportOverwritePopup", "opened", True, timeout_ms=15000)


def leave_psbt_save_confirm(session):
    if visible(session, "psbtExportRejectButton"):
        session.gui.click("psbtExportRejectButton")
    session.gui.wait_for_property("psbtExportOverwritePopup", "visible", False, timeout_ms=10000)
    close_popup(session, "transactionReviewPopup")


def go_psbt_sign_only(session):
    gui = session.gui
    tmp = Path(session.harness.tmpdir)
    sign_only = session.rpc("walletcreatefundedpsbt", [[], [{session.data["psbt_recipient"]: 0.02}]], wallet="Everyday")
    (tmp / "tour-sign-only.psbt").write_text(sign_only["psbt"], encoding="utf8")
    session.data["sign_psbt_path"] = str(tmp / "tour-sign-only.psbt")
    import_psbt("sign_psbt_path")(session)
    gui.wait_for_property("sendTransactionReviewSignOnlyButton", "visible", True, timeout_ms=15000)
    gui.wait_for_property("sendTransactionReviewSignOnlyButton", "enabled", True, timeout_ms=15000)
    gui.click("sendTransactionReviewSignOnlyButton")
    gui.wait_for_property("sendTransactionReviewReadyPill", "visible", True, timeout_ms=30000)


def go_psbt_broadcast(session):
    gui = session.gui
    tmp = Path(session.harness.tmpdir)
    ready = session.rpc("walletcreatefundedpsbt", [[], [{session.data["psbt_recipient"]: 0.015}]], wallet="Everyday")
    ready_signed = session.rpc("walletprocesspsbt", [ready["psbt"], True, "ALL", True, True], wallet="Everyday")
    (tmp / "tour-ready-broadcast.psbt").write_text(ready_signed["psbt"], encoding="utf8")
    session.data["signed_psbt_path"] = str(tmp / "tour-ready-broadcast.psbt")
    import_psbt("signed_psbt_path")(session)
    gui.wait_for_property("sendTransactionReviewReadyPill", "visible", True, timeout_ms=15000)
    gui.wait_for_property("sendTransactionReviewSendButton", "enabled", True, timeout_ms=15000)
    gui.click("sendTransactionReviewSendButton")
    gui.wait_for_page("sendCompletePage", timeout_ms=30000)


def go_vault_review(session):
    gui = session.gui
    select_wallet(session, "Vault")
    go_send(session)
    gui.set_text("sendAddressInput", session.data["merchant_address"])
    gui.set_text("sendAmountInput", "0.1")
    gui.wait_for_property("sendReviewButton", "enabled", True, timeout_ms=30000)
    gui.click("sendReviewButton")
    gui.wait_for_property("reviewPassphrasePopup", "opened", True)
    gui.set_text("reviewPassphraseField", "wrong password")


def go_vault_password_error(session):
    gui = session.gui
    if not visible(session, "reviewPassphrasePopup"):
        go_vault_review(session)
    gui.set_text("reviewPassphraseField", "wrong password")
    gui.wait_for_property("reviewPassphraseConfirmButton", "enabled", True, timeout_ms=10000)
    gui.click("reviewPassphraseConfirmButton")
    gui.wait_for_property("reviewPassphraseErrorText", "visible", True, timeout_ms=15000)
    assert gui.get_text("reviewPassphraseErrorText"), "Expected send passphrase error text"
    assert gui.get_property("sendPage", "prepareTransactionErrorText") == "", (
        "Expected send form error banner to stay empty while passphrase popup is open"
    )


def ensure_vault(session):
    if session.gui.get_property("walletBadge", "text") != "Vault":
        select_wallet(session, "Vault")


def go_vault_speed_up(session):
    close_popup(session, "reviewPassphrasePopup")
    ensure_vault(session)
    open_activity_row(session, session.data["vault_unconfirmed_txid"])
    session.gui.click("speedUpBannerPrimaryButton")
    session.gui.wait_for_property("speedUpOverlay", "opened", True)
    session.gui.wait_for_property("updateTransactionButton", "enabled", True, timeout_ms=30000)
    session.gui.click("updateTransactionButton")
    session.gui.wait_for_property("speedUpPassphrasePopup", "opened", True)


def go_vault_speed_up_password_error(session):
    gui = session.gui
    if not visible(session, "speedUpPassphrasePopup"):
        go_vault_speed_up(session)
    gui.set_text("speedUpPassphraseField", "wrong password")
    gui.wait_for_property("speedUpPassphraseConfirmButton", "enabled", True, timeout_ms=10000)
    gui.click("speedUpPassphraseConfirmButton")
    gui.wait_for_property("speedUpPassphraseErrorText", "visible", True, timeout_ms=15000)


def leave_vault_speed_up(session):
    close_popup(session, "speedUpPassphrasePopup")
    leave_activity_details(session)


def go_vault_change_password(session):
    ensure_vault(session)
    wallet_settings_row("walletPasswordRow", "walletPasswordSettingsPage")(session)


def go_vault_change_password_error(session):
    gui = session.gui
    ensure_vault(session)
    if not visible(session, "walletPasswordSettingsPage"):
        wallet_settings_row("walletPasswordRow", "walletPasswordSettingsPage")(session)
    gui.set_text("walletPasswordCurrentField", "wrong current password")
    gui.set_text("walletPasswordNewField", "new tour password")
    gui.set_text("walletPasswordConfirmField", "new tour password")
    gui.wait_for_property("walletPasswordSaveButton", "enabled", True, timeout_ms=10000)
    gui.click("walletPasswordSaveButton")
    gui.wait_for_property("walletPasswordResultBanner", "shown", True, timeout_ms=30000)


def leave_vault(session):
    reset_wallet_settings(session)
    close_settings(session)
    select_wallet(session, "Everyday")


# Wallet settings

def wallet_settings_row(row, page):
    def go(session):
        open_settings(session, "wallet")
        session.gui.wait_for_page("walletSettingsPage")
        session.gui.click(row)
        session.gui.wait_for_page(page, timeout_ms=10000)
    return go


def go_address_details(session):
    wallet_settings_row("walletAddressesRow", "addressListPage")(session)
    click_first_row(session, "addressListView", "addressRowDetailsButton")
    session.gui.wait_for_property("addressDetailsPopup", "opened", True)


def go_address_note_edit(session):
    gui = session.gui
    if not visible(session, "addressDetailsPopup"):
        go_address_details(session)
    type_into(session, "addressDetailsNoteField", "Updated shop till note")
    gui.wait_for_property("addressDetailsSaveNoteButton", "visible", True, timeout_ms=10000)


def leave_address_note_edit(session):
    if visible(session, "addressDetailsDiscardNoteButton"):
        session.gui.click("addressDetailsDiscardNoteButton")
    close_popup(session, "addressDetailsPopup")
    reset_wallet_settings(session)


def coins_menu(button, menu):
    def go(session):
        if not visible(session, "walletCoinsPage"):
            wallet_settings_row("walletCoinsRow", "walletCoinsPage")(session)
        session.gui.click(button)
        session.gui.wait_for_property(menu, "opened", True)
    return go


def go_coin_menu(session):
    if not visible(session, "walletCoinsPage"):
        wallet_settings_row("walletCoinsRow", "walletCoinsPage")(session)
    session.gui.context_click("coinSelectionItem_0")
    session.gui.wait_for_property("walletCoinContextMenu", "opened", True)


def go_coin_locked(session):
    gui = session.gui
    if not visible(session, "walletCoinContextMenu"):
        go_coin_menu(session)
    click_menu_item(session, "walletCoinLockToggle")
    gui.wait_for_property("coinSelectionItem_0", "locked", True, timeout_ms=15000)


def leave_coin_locked(session):
    gui = session.gui
    if visible(session, "walletCoinsPage") and gui.get_property("coinSelectionItem_0", "locked"):
        gui.context_click("coinSelectionItem_0")
        gui.wait_for_property("walletCoinContextMenu", "opened", True)
        click_menu_item(session, "walletCoinLockToggle")
        gui.wait_for_property("coinSelectionItem_0", "locked", False, timeout_ms=15000)
    reset_wallet_settings(session)


def go_password_mismatch(session):
    gui = session.gui
    if not visible(session, "walletPasswordSettingsPage"):
        wallet_settings_row("walletPasswordRow", "walletPasswordSettingsPage")(session)
    gui.set_text("walletPasswordNewField", "first tour password")
    gui.set_text("walletPasswordConfirmField", "different password")
    gui.click("walletPasswordNewVisibilityToggle")
    gui.settle()


def go_sign_message_result(session):
    gui = session.gui
    if not visible(session, "signVerifyMessagePage"):
        wallet_settings_row("walletSignVerifyMessageRow", "signVerifyMessagePage")(session)
    type_into(session, "signMessageAddressField", session.data["legacy_address"])
    type_into(session, "signMessageMessageField", "Verify Bitcoin Core App")
    gui.wait_for_property("signMessageButton", "enabled", True, timeout_ms=15000)
    gui.click("signMessageButton")
    gui.wait_for_property("signMessageSignatureOutput", "visible", True, timeout_ms=30000)
    session.data["signed_message_sig"] = gui.get_text("signMessageSignatureText")
    gui.invoke("signMessageCopySignatureButton", "forceActiveFocus")
    gui.settle()


def go_verify_message_result(session):
    gui = session.gui
    if "signed_message_sig" not in session.data:
        go_sign_message_result(session)
    gui.click("verifyMessageTab")
    gui.wait_for_property("verifyMessageAddressField", "visible", True, timeout_ms=10000)
    type_into(session, "verifyMessageAddressField", session.data["legacy_address"])
    type_into(session, "verifyMessageMessageField", "Verify Bitcoin Core App")
    type_into(session, "verifyMessageSignatureField", session.data["signed_message_sig"])
    gui.wait_for_property("verifyMessageButton", "enabled", True, timeout_ms=15000)
    gui.click("verifyMessageButton")
    gui.wait_for_property("verifyMessageResultBanner", "shown", True, timeout_ms=30000)
    gui.invoke("verifyMessageResultBanner", "forceActiveFocus")
    gui.settle()


def go_descriptor_detail(session):
    wallet_settings_row("walletDescriptorsRow", "walletDescriptorsPage")(session)
    session.gui.click("descriptorsType_bech32")
    session.gui.wait_for_page("walletDescriptorDetailPage", timeout_ms=10000)


def go_backup(session):
    open_settings(session, "wallet")
    session.gui.wait_for_page("walletSettingsPage")
    session.gui.click("walletBackupRow")
    session.gui.wait_for_property("backupWalletPopup", "opened", True)


def go_backup_watch_only(session):
    if not visible(session, "backupWalletPopup"):
        go_backup(session)
    session.gui.click("backupTypeWatchOnly")


def go_backup_confirm(session):
    gui = session.gui
    close_popup(session, "backupWalletPopup")
    open_settings(session, "wallet")
    gui.wait_for_page("walletSettingsPage")
    gui.set_text("walletSettingsBackupPathField", session.data["existing_backup_path"])
    gui.click("walletBackupRow")
    gui.wait_for_property("walletBackupOverwritePopup", "opened", True, timeout_ms=15000)


def leave_backup_confirm(session):
    if visible(session, "walletBackupOverwriteRejectButton"):
        session.gui.click("walletBackupOverwriteRejectButton")
    session.gui.wait_for_property("walletBackupOverwritePopup", "visible", False, timeout_ms=10000)


# Add wallet

def go_add_wallet(session):
    gui = session.gui
    close_settings(session)
    session.harness.open_create_wallet_wizard()
    gui.wait_for_property("walletCreationModal", "opened", True, timeout_ms=10000)
    gui.wait_for_page("walletCreationTypePage", timeout_ms=10000)


def add_wallet_type(type_button, page):
    def go(session):
        go_add_wallet(session)
        session.gui.click(type_button)
        session.gui.wait_for_page(page, timeout_ms=10000)
    return go


def go_create_wallet_filled(session):
    gui = session.gui
    add_wallet_type("walletTypeRegular", "createWalletFormPage")(session)
    gui.set_text("createWalletNameInput", "Savings")
    gui.set_text("createWalletPasswordInput", WALLET_PASSWORD)
    gui.set_text("createWalletPasswordRepeatInput", WALLET_PASSWORD)


def go_wallet_created(session):
    gui = session.gui
    if not visible(session, "createWalletFormPage"):
        go_create_wallet_filled(session)
    gui.click("createWalletPasswordConfirmToggle")
    gui.wait_for_property("createWalletFormCreateButton", "enabled", True)
    gui.click("createWalletFormCreateButton")
    gui.wait_for_page("walletCreationReadyPage", timeout_ms=30000)


def leave_wallet_created(session):
    session.gui.click("createWalletReadyDoneButton")
    session.gui.wait_for_property("walletBadge", "text", "Savings", timeout_ms=30000)
    select_wallet(session, "Everyday")


def go_wallet_closed(session):
    gui = session.gui
    go_wallet_select(session)
    gui.wait_for_property("walletSelectList", "moving", False)
    gui.click("walletSelectActions_Vault")
    gui.wait_for_property("walletSelectActionsMenu_Vault", "opened", True, timeout_ms=10000)
    click_menu_item(session, "walletSelectClose_Vault")
    gui.wait_for_property("walletCloseConfirmationPopup", "opened", True, timeout_ms=10000)
    gui.click("walletCloseConfirmationConfirmButton")
    wait_until(session, lambda: not visible(session, "walletCloseConfirmationPopup"), "the close confirmation to close")
    wait_until(session, lambda: "Vault" not in session.rpc("listwallets"), "Vault wallet to close")
    go_wallet_select(session)
    gui.wait_for_property("walletSelectSection_closed", "visible", True, timeout_ms=15000)
    gui.wait_for_property("walletSelectItem_Vault", "visible", True, timeout_ms=15000)


def leave_wallet_closed(session):
    gui = session.gui
    def reopen():
        if "Vault" in session.rpc("listwallets"):
            return True
        if visible(session, "walletLoadErrorPopupDismissButton"):
            gui.click("walletLoadErrorPopupDismissButton")
            wait_until(session, lambda: not visible(session, "walletLoadErrorPopup"), "load error alert to close", timeout=10)
            time.sleep(0.3)
            return False
        if visible(session, "walletSelectItem_Vault") and gui.get_property("walletSelectItem_Vault", "enabled"):
            gui.click("walletSelectItem_Vault")
            gui.settle()
        return "Vault" in session.rpc("listwallets")
    wait_until(session, reopen, "Vault wallet to reopen", timeout=30)
    close_popup(session, "walletSelectPopup")
    if gui.get_property("walletBadge", "text") != "Everyday":
        select_wallet(session, "Everyday")


def go_watch_only_filled(session):
    gui = session.gui
    add_wallet_type("walletTypeViewOnly", "createWalletFormPage")(session)
    gui.set_text("createWalletNameInput", "Merchant watch-only")
    type_into(session, "watchOnlyXpubInput", session.data["merchant_descriptors"])
    gui.wait_for_property("watchOnlyImportRows", "visible", True, timeout_ms=30000)


def go_watch_only_created(session):
    gui = session.gui
    if not visible(session, "createWalletFormPage"):
        go_watch_only_filled(session)
    gui.wait_for_property("createWalletFormCreateButton", "enabled", True, timeout_ms=30000)
    gui.click("createWalletFormCreateButton")
    gui.wait_for_page("walletCreationReadyPage", timeout_ms=60000)


def leave_watch_only_created(session):
    session.gui.click("createWalletReadyDoneButton")
    session.gui.wait_for_property("walletBadge", "text", "Merchant watch-only", timeout_ms=30000)


def go_watch_only_receive(session):
    if session.gui.get_property("walletBadge", "text") != "Merchant watch-only":
        select_wallet(session, "Merchant watch-only")
    go_receive(session)


def go_watch_only_unsigned_psbt(session):
    gui = session.gui
    if gui.get_property("walletBadge", "text") != "Merchant watch-only":
        select_wallet(session, "Merchant watch-only")
    wait_until(session, lambda: gui.get_property("walletBadge", "balanceSatoshi") > 0, "watch-only balance to load")
    go_send(session)
    reset_send_form(session)
    gui.set_text("sendAddressInput", session.data["merchant_address"])
    gui.set_text("sendAmountInput", "0.1")
    gui.wait_for_property("sendReviewButton", "enabled", True, timeout_ms=30000)
    gui.click("sendReviewButton")
    gui.wait_for_property("transactionReviewPopup", "opened", True, timeout_ms=30000)
    gui.wait_for_page("sendTransactionReviewPage")
    gui.wait_for_property("sendTransactionReviewPage", "detailsReady", True, timeout_ms=30000)
    gui.wait_for_property("sendTransactionReviewWarning", "visible", True, timeout_ms=15000)


def leave_watch_only_unsigned_psbt(session):
    close_popup(session, "transactionReviewPopup")
    select_wallet(session, "Everyday")


def import_wallet_file(path_key, page):
    def go(session):
        gui = session.gui
        go_add_wallet(session)
        gui.set_text("importWalletPathField", session.data[path_key])
        gui.click("walletTypeImport")
        gui.wait_for_page(page, timeout_ms=30000)
    return go


def leave_import_success(session):
    session.gui.click("importWalletSuccessOverviewButton")
    session.gui.wait_for_property("walletBadge", "text", "Holiday", timeout_ms=30000)
    select_wallet(session, "Everyday")


def leave_add_wallet(session):
    close_popup(session, "walletCreationModal")


# Settings

def settings_section(section, page, button="desktopWalletSettingsTabButton"):
    def go(session):
        open_settings(session, section, button)
        session.gui.wait_for_page(page, timeout_ms=10000)
    return go


def settings_subpage(section, page, row, subpage):
    def go(session):
        settings_section(section, page)(session)
        session.gui.click(row)
        session.gui.wait_for_page(subpage, timeout_ms=10000)
    return go


def go_console_with_output(session):
    gui = session.gui
    settings_section("rpc-console", "rpcConsoleSettingsPage")(session)
    gui.set_text("consoleInput", "getblockchaininfo")
    gui.invoke("rpcConsole", "submitCommand", ["getblockchaininfo"])
    gui.wait_for_property("rpcConsole", "executing", False, timeout_ms=30000)


def go_console_autocomplete(session):
    type_into(session, "consoleInput", "getblock")
    session.gui.wait_for_property("consoleAutocompletePopup", "opened", True)


def leave_console_autocomplete(session):
    close_popup(session, "consoleAutocompletePopup")
    session.gui.set_text("consoleInput", "")


def go_console_menu(session):
    session.gui.context_click("consoleOutputArea")
    session.gui.wait_for_property("consoleOutputMenu", "opened", True)


def go_console_wallet_rpc(session):
    gui = session.gui
    if not visible(session, "rpcConsoleSettingsPage"):
        settings_section("rpc-console", "rpcConsoleSettingsPage")(session)
    gui.set_text("consoleInput", "")
    gui.invoke("rpcConsole", "clearInputOrOutput")
    gui.set_text("consoleInput", "getwalletinfo")
    gui.invoke("rpcConsole", "submitCommand", ["getwalletinfo"])
    gui.wait_for_property("rpcConsole", "executing", False, timeout_ms=30000)


def display_picker(button, menu):
    def go(session):
        settings_section("display", "displaySettingsPage")(session)
        session.gui.click(button)
        session.gui.wait_for_property(menu, "opened", True, timeout_ms=10000)
    return go


def go_transaction_urls(session):
    gui = session.gui
    settings_section("display", "displaySettingsPage")(session)
    gui.click("displayTransactionUrlsRow")
    gui.wait_for_property("thirdPartyTransactionUrlsInput", "visible", True, timeout_ms=10000)
    gui.set_text("thirdPartyTransactionUrlsInput", "https://example.com/tx/%s")
    gui.invoke("thirdPartyTransactionUrlsInput", "accepted")
    gui.settle()
    session.data["transaction_urls_configured"] = True


def go_transaction_explorer_link(session):
    gui = session.gui
    if not session.data.get("transaction_urls_configured"):
        go_transaction_urls(session)
        reset_settings_section("display")(session)
    open_activity_row(session, "Salary")
    gui.click("transactionDetailMoreButton")
    gui.wait_for_property("transactionDetailMoreMenu", "opened", True, timeout_ms=10000)
    gui.wait_for_property("transactionExplorerLink_0", "visible", True, timeout_ms=15000)
    gui.wait_for_property("transactionExplorerLink_0", "enabled", True, timeout_ms=15000)
    gui.click("transactionExplorerLink_0")
    gui.wait_for_property("transactionExternalLinkPopup", "opened", True, timeout_ms=10000)


def leave_transaction_explorer_link(session):
    gui = session.gui
    close_popup(session, "transactionExternalLinkPopup")
    leave_activity_details(session)
    settings_section("display", "displaySettingsPage")(session)
    gui.click("displayTransactionUrlsRow")
    gui.wait_for_property("thirdPartyTransactionUrlsInput", "visible", True, timeout_ms=10000)
    gui.set_text("thirdPartyTransactionUrlsInput", "")
    gui.invoke("thirdPartyTransactionUrlsInput", "accepted")
    gui.settle()
    session.data["transaction_urls_configured"] = False
    reset_settings_section("display")(session)
    close_settings(session)


def go_proxy_discard(session):
    gui = session.gui
    if not visible(session, "proxySettingsPage"):
        settings_subpage("connection", "connectionSettingsPage", "proxySettingsRow", "proxySettingsPage")(session)
    if not gui.get_property("proxyEnableSwitch", "checked"):
        gui.wait_for_property("proxyEnableSwitch", "enabled", True, timeout_ms=10000)
        gui.click("proxyEnableSwitch")
        gui.wait_for_property("proxyEnableSwitch", "checked", True, timeout_ms=10000)
    gui.set_text("proxyAddressInput", "127.0.0.1:9050")
    gui.wait_for_property("proxySettingsSaveButton", "enabled", True, timeout_ms=10000)
    gui.click("proxySettingsBackButton")
    gui.wait_for_property("discardProxyChangesPopup", "opened", True, timeout_ms=10000)


def check_proxy_discard(session):
    enabled = session.gui.get_property("discardProxyChangesSaveButton", "enabled")
    assert enabled is True, f"Expected discardProxyChangesSaveButton.enabled True, got {enabled!r}"


def _read_settings_json(session):
    path = Path(session.harness.gui_datadir) / "regtest" / "settings.json"
    if not path.exists():
        return {}
    return json.loads(path.read_text(encoding="utf8"))


def go_connection_restart_notice(session):
    gui = session.gui
    if not visible(session, "discardProxyChangesPopup"):
        go_proxy_discard(session)
    gui.click("discardProxyChangesSaveButton")
    wait_until(session, lambda: not visible(session, "discardProxyChangesPopup"),
               "discard proxy changes popup to close", timeout=10)
    gui.wait_for_page("connectionSettingsPage", timeout_ms=10000)
    gui.wait_for_property("connectionRestartNotice", "visible", True, timeout_ms=15000)


def check_connection_restart_notice(session):
    assert session.gui.get_property("connectionRestartNotice", "visible") is True, (
        "Expected connectionRestartNotice visible after saving proxy"
    )
    settings = _read_settings_json(session)
    assert settings.get("proxy") == "127.0.0.1:9050", f"Expected saved proxy 127.0.0.1:9050, got {settings!r}"
    assert settings.get("onion") is not False, f"Expected onion not disabled when saving default proxy, got {settings!r}"


def leave_connection_restart_notice(session):
    gui = session.gui
    if not visible(session, "proxySettingsPage"):
        if not visible(session, "connectionSettingsPage"):
            settings_section("connection", "connectionSettingsPage")(session)
        gui.click("proxySettingsRow")
        gui.wait_for_page("proxySettingsPage", timeout_ms=10000)
    gui.wait_for_property("proxyEnableSwitch", "enabled", True, timeout_ms=10000)
    if gui.get_property("proxyEnableSwitch", "checked"):
        gui.click("proxyEnableSwitch")
        gui.wait_for_property("proxyEnableSwitch", "checked", False, timeout_ms=10000)
    gui.wait_for_property("proxySettingsSaveButton", "enabled", True, timeout_ms=10000)
    gui.click("proxySettingsSaveButton")
    wait_until(
        session,
        lambda: _read_settings_json(session).get("proxy") != "127.0.0.1:9050",
        "proxy setting to revert",
        timeout=15,
    )
    reset_settings_section("connection")(session)


def go_network_traffic_range(session):
    gui = session.gui
    if not visible(session, "networkTrafficSettingsPage"):
        settings_section("network-traffic", "networkTrafficSettingsPage")(session)
    gui.click("networkTrafficRangePickerOption_1")
    gui.wait_for_property("networkTrafficRangePicker", "currentIndex", 1, timeout_ms=10000)


def leave_network_traffic_range(session):
    if visible(session, "networkTrafficSettingsPage"):
        session.gui.click("networkTrafficRangePickerOption_0")
        session.gui.wait_for_property("networkTrafficRangePicker", "currentIndex", 0, timeout_ms=10000)


def debug_log_menu(button, menu):
    def go(session):
        settings_section("debug-log", "debugLogView")(session)
        session.gui.click(button)
        session.gui.wait_for_property(menu, "opened", True)
    return go


def display_option(apply, undo, title):
    """Show Activity with one Display option changed, then change it back."""
    def go(session):
        settings_section("display", "displaySettingsPage")(session)
        apply(session.gui)
        go_activity(session)
    def leave(session):
        settings_section("display", "displaySettingsPage")(session)
        undo(session.gui)
        close_settings(session)
    return go, leave


def choose_unit(unit):
    def choose(gui):
        gui.click("displayUnitPickerButton")
        gui.wait_for_property(f"displayUnit{unit}", "visible", True)
        gui.click(f"displayUnit{unit}")
    return choose


SATS_GO, SATS_LEAVE = display_option(choose_unit("SAT"), choose_unit("BTC"), "")
def flip_hide_amounts(gui):
    # The switch reports a press but not a click to the bridge; flip it as its own handler does.
    gui.invoke("displayHideAmountsRowSwitch", "toggle")
    gui.invoke("displayHideAmountsRowSwitch", "toggled")


HIDDEN_GO, HIDDEN_LEAVE = display_option(flip_hide_amounts, flip_hide_amounts, "")


WALLET = [
    # Node
    Stop("block-clock", "node", "Block clock", go_block_clock, ("blockClock",)),
    Stop("node-details", "node", "Node information", go_node_details, ("nodeInformationPopup",), leave=closes("nodeInformationPopup")),
    Stop("node-warnings", "node", "Node warnings", go_node_warnings, ("nodeWarningsPopup",), leave=closes("nodeWarningsPopup")),
    Stop("runtime-dialog", "node", "A message from the node", go_runtime_dialog, ("nodeRuntimeDialog",), leave=leave_runtime_dialog),
    Stop("peers", "node", "Peers", go_peers, ("peersList",)),
    Stop("peers-sort", "node", "Sort peers", peers_menu("peerSortButton", "peerSortMenu"), ("peerSortMenu",),
         leave=closes("peerSortMenu")),
    Stop("peers-filter", "node", "Filter peers by direction", peers_menu("peerDirectionFilterButton", "peerDirectionFilterMenu"),
         ("peerDirectionFilterMenu",), leave=closes("peerDirectionFilterMenu")),
    Stop("peer-row-menu", "node", "A peer's actions", go_peer_row_menu, ("peerRowActionsMenu",), leave=closes("peerRowActionsMenu")),
    Stop("peer-details", "node", "Peer details", go_peer_details, ("peerDetails",), check=check_peer_details),
    Stop("peer-relay", "node", "Peer relay data", go_peer_section(1, "peerBlocksSection"),
         ("peerBlocksSection", "peerAddressesSection"), check=check_peer_relay),
    Stop("peer-traffic", "node", "Peer network traffic", go_peer_section(2, "peerNetworkTrafficTable"),
         ("peerNetworkTrafficTable",), leave=leave_peer_sections),
    Stop("peer-actions", "node", "Peer actions", go_peer_actions, ("peerActionsMenu",), leave=closes("peerActionsMenu")),
    Stop("disconnect-peer", "node", "Disconnect a peer", go_peer_disconnect, ("disconnectConfirmationPopup",),
         leave=closes("disconnectConfirmationPopup")),
    Stop("ban-peer", "node", "Ban a peer", go_peer_ban, ("banConfirmationPopup",), leave=closes("banConfirmationPopup")),
    Stop("banned-peers", "node", "Banned peers", go_banned_peers, ("bannedPeersPopup",), leave=closes("bannedPeersPopup")),
    # Wallet
    Stop("wallet-select", "wallet", "Wallet selector", go_wallet_select, ("walletSelectPopup",), leave=closes("walletSelectPopup")),
    Stop("wallet-actions", "wallet", "A wallet's actions", go_wallet_actions, ("walletSelectActionsMenu_Everyday",),
         leave=closes("walletSelectActionsMenu_Everyday", "walletSelectPopup")),
    Stop("close-wallet", "wallet", "Close a wallet", go_close_confirmation, ("walletCloseConfirmationPopup",),
         leave=closes("walletCloseConfirmationPopup", "walletSelectPopup")),
    Stop("activity", "wallet", "Activity", go_activity, ("activityListView",), check=check_activity),
    Stop("activity-more", "wallet", "Activity options", activity_popup("activityMoreButton", "activityMoreMenu"), ("activityMoreMenu",),
         leave=closes("activityMoreMenu")),
    Stop("activity-type-filter", "wallet", "Filter by type", activity_popup("activityTypeFilterButton", "activityTypeFilterPopup"),
         ("activityTypeFilterPopup",), leave=closes("activityTypeFilterPopup")),
    Stop("activity-date-filter", "wallet", "Filter by date", activity_popup("activityDateFilterButton", "activityDateFilterPopup"),
         ("activityDateFilterPopup",), leave=closes("activityDateFilterPopup")),
    Stop("activity-date-calendar", "wallet", "Custom date range calendar", go_activity_date_calendar,
         ("activityCalendar",), leave=closes("activityDateFilterPopup")),
    Stop("activity-amount-filter", "wallet", "Filter by amount", activity_popup("activityAmountFilterButton", "activityAmountFilterPopup"),
         ("activityAmountFilterPopup",), leave=closes("activityAmountFilterPopup")),
    Stop("activity-row-menu", "wallet", "A transaction's actions", go_activity_row_menu, ("activityRowContextMenu",),
         leave=closes("activityRowContextMenu")),
    # Escape would close this alert without acknowledging the result, and it
    # would come back with Activity; the Close button acknowledges it.
    Stop("activity-export", "wallet", "Activity exported to CSV", go_activity_export, ("activityExportResultPopup",),
         leave=lambda s: (s.gui.click("activityExportResultCloseButton"),
                          s.gui.wait_for_property("activityExportResultPopup", "visible", False))),
    Stop("activity-search", "wallet", "Activity search", go_activity_search, ("activityListView",), leave=clear_activity_search),
    Stop("transaction-details", "wallet", "Transaction details", go_transaction_details, ("activityDetailsPage",),
         check=check_transaction_details),
    Stop("transaction-menu", "wallet", "Transaction options", go_transaction_menu, ("transactionDetailMoreMenu",)),
    Stop("transaction-expanded", "wallet", "All inputs and outputs", go_transaction_expanded, ("transactionAllOutputs",)),
    Stop("transaction-entry", "wallet", "One input or output", go_transaction_entry, ("transactionEntryPopup",),
         leave=leave_activity_details),
    Stop("immature", "wallet", "A newly mined payment", go_immature, ("transactionMaturityBanner",), leave=leave_activity_details),
    Stop("speed-up", "wallet", "Speed up a payment", go_speed_up, ("speedUpOverlay",)),
    Stop("speed-up-complete", "wallet", "Payment sped up", go_speed_up_complete, ("speedUpCompletePopup",),
         leave=leave_activity_details),
    Stop("replaced", "wallet", "A replaced payment", go_replaced, ("replacedBanner",), leave=leave_activity_details),
    Stop("receive", "wallet", "Receive", go_receive, ("receivePage",), check=check_receive),
    Stop("receive-more", "wallet", "Receive options", receive_menu("receiveMoreButton", "receiveMoreMenu"), ("receiveMoreMenu",),
         leave=closes("receiveMoreMenu")),
    Stop("receive-address-type", "wallet", "Address type", receive_menu("receiveAddressSettingsButton", "receiveAddressTypeMenu"),
         ("receiveAddressTypeMenu",), leave=closes("receiveAddressTypeMenu")),
    Stop("receive-request", "wallet", "Payment request being written", go_receive_filled, ("receivePage",)),
    Stop("request-saved", "wallet", "Saved payment request", go_request_saved, ("paymentRequestModal",)),
    Stop("request-menu", "wallet", "Payment request options", go_request_menu, ("paymentRequestMoreMenu",)),
    Stop("request-qr-menu", "wallet", "QR code actions", go_request_qr_menu, ("savedRequestQrContextMenu",),
         leave=closes("savedRequestQrContextMenu")),
    Stop("request-edited", "wallet", "Edited payment request", go_request_edited,
         ("paymentRequestModal", "savedRequestUnappliedEdits"), check=check_request_edited),
    Stop("request-unsaved-close", "wallet", "Discard unsaved request edits", go_request_unsaved_close,
         ("receiveDiscardCloseButton",), leave=leave_request_unsaved_close, check=check_request_unsaved_close),
    Stop("request-in-activity", "wallet", "A saved request in Activity", go_request_in_activity, ("activityListView",)),
    Stop("request-row-menu", "wallet", "A saved request's actions", go_request_row_menu, ("activityRequestContextMenu",)),
    Stop("request-delete-confirm", "wallet", "Delete a payment request", go_request_delete_confirm,
         ("activityDeletePaymentRequestConfirmation",), leave=leave_request_delete_confirm),
    Stop("send", "wallet", "Send", go_send, ("sendPage",)),
    Stop("send-options", "wallet", "Send options", go_send_options, ("sendOptionsPopup",), leave=closes("sendOptionsPopup")),
    Stop("payment-uri", "wallet", "Open a payment request", go_uri_import, ("sendUriImportPopup",)),
    Stop("payment-uri-applied", "wallet", "Payment request applied to Send", go_uri_applied, ("sendPaymentRequestSection",),
         leave=reset_send_form),
    Stop("send-validation-error", "wallet", "Send validation errors", go_send_validation_error, ("sendPage",),
         leave=reset_send_form, allowed_truncation=("amountStaticText",)),
    Stop("send-multi-recipient", "wallet", "Send to multiple recipients", go_send_multi_recipient, ("sendRecipientCard_1",),
         leave=reset_send_form),
    Stop("send-use-maximum", "wallet", "Send using maximum amount", go_send_use_maximum, ("sendPage",)),
    Stop("send-sweep-alert", "wallet", "Confirm sending all funds", go_send_sweep_alert, ("sendReviewSweepAlert",),
         leave=leave_send_sweep_alert),
    Stop("send-filled", "wallet", "Send with a recipient", go_send_filled, ("sendPage",)),
    Stop("custom-fee", "wallet", "A custom fee", go_custom_fee, ("feeSelectionCustomRateRow",), leave=leave_custom_fee),
    Stop("coin-selection", "wallet", "Coin selection", go_coin_selection, ("coinSelectionPopup",), leave=leave_coin_selection),
    Stop("send-review", "wallet", "Review a payment", go_send_review, ("sendTransactionReviewPage",),
         check=lambda s: check_review_layout(s, check_top=True, context="wallet/send-review")),
    Stop("send-complete", "wallet", "Payment sent", go_send_complete, ("sendCompletePage",), leave=leave_send_complete),
    Stop("psbt-review", "wallet", "Review an imported PSBT", import_psbt("psbt_path"),
         ("sendTransactionReviewPage",),
         check=lambda s: check_review_layout(s, check_top=True, check_colors=True, context="wallet/psbt-review")),
    Stop("psbt-save-confirm", "wallet", "Replace an existing PSBT file", go_psbt_save_confirm, ("psbtExportOverwritePopup",),
         leave=leave_psbt_save_confirm),
    Stop("psbt-sign-only", "wallet", "PSBT signed and ready to broadcast", go_psbt_sign_only,
         ("sendTransactionReviewReadyPill",), leave=closes("transactionReviewPopup"),
         check=lambda s: check_review_layout(s, check_colors=True, context="wallet/psbt-sign-only")),
    Stop("psbt-broadcast", "wallet", "Imported PSBT broadcast", go_psbt_broadcast, ("sendCompletePage",),
         leave=leave_send_complete),
    Stop("psbt-unsupported", "wallet", "A file that is not a PSBT", import_psbt("bad_psbt_path", "unsupportedPsbtPopup"),
         ("unsupportedPsbtPopup",), leave=closes("unsupportedPsbtPopup")),
    Stop("psbt-known", "wallet", "A PSBT the wallet already has", import_psbt("known_psbt_path", "knownPsbtTxPopup"),
         ("knownPsbtTxPopup",), leave=closes("knownPsbtTxPopup")),
    # Encrypted wallet
    Stop("send-password", "encrypted-wallet", "Password to send", go_vault_review, ("reviewPassphrasePopup",)),
    Stop("send-password-error", "encrypted-wallet", "Wrong password to send", go_vault_password_error,
         ("reviewPassphraseErrorText",)),
    Stop("speed-up-password", "encrypted-wallet", "Password to speed up", go_vault_speed_up, ("speedUpPassphrasePopup",)),
    Stop("speed-up-password-error", "encrypted-wallet", "Wrong wallet password", go_vault_speed_up_password_error,
         ("speedUpPassphraseErrorText",), leave=leave_vault_speed_up),
    Stop("change-password", "encrypted-wallet", "Change the wallet password", go_vault_change_password,
         ("walletPasswordSettingsPage",)),
    Stop("change-password-error", "encrypted-wallet", "Wrong current wallet password", go_vault_change_password_error,
         ("walletPasswordResultBanner",), leave=leave_vault),
    # Pay and confirm the saved request only after the unconfirmed Vault tx has
    # been exercised by speed-up-password and speed-up-password-error.
    Stop("request-paid", "wallet", "Paid payment request", go_request_paid,
         ("transactionPaymentRequestModal", "transactionPaymentRequestModal/savedRequestSharingError"),
         leave=leave_request_paid, check=check_request_paid),
    # Wallet settings
    Stop("overview", "wallet-settings", "Wallet settings", settings_section("wallet", "walletSettingsPage"), ("walletSettingsPage",)),
    Stop("addresses", "wallet-settings", "Addresses", wallet_settings_row("walletAddressesRow", "addressListPage"),
         ("addressListPage",)),
    Stop("address-details", "wallet-settings", "One address", go_address_details, ("addressDetailsPopup",)),
    Stop("address-note-edit", "wallet-settings", "Edit an address note", go_address_note_edit,
         ("addressDetailsSaveNoteButton",), leave=leave_address_note_edit),
    Stop("coins", "wallet-settings", "Coins", wallet_settings_row("walletCoinsRow", "walletCoinsPage"), ("walletCoinsPage",),
         check=check_wallet_coins),
    Stop("coins-sort", "wallet-settings", "Sort coins", coins_menu("coinBrowserSortButton", "coinBrowserSortMenu"),
         ("coinBrowserSortMenu",), leave=closes("coinBrowserSortMenu")),
    Stop("coins-group", "wallet-settings", "Group coins", coins_menu("coinBrowserGroupButton", "coinBrowserGroupMenu"),
         ("coinBrowserGroupMenu",), leave=closes("coinBrowserGroupMenu")),
    Stop("coins-filter", "wallet-settings", "Filter coins", coins_menu("coinBrowserFilterButton", "coinBrowserFilterMenu"),
         ("coinBrowserFilterMenu",), leave=closes("coinBrowserFilterMenu")),
    Stop("coins-amount-filter", "wallet-settings", "Filter coins by amount",
         coins_menu("coinBrowserAmountFilterButton", "coinBrowserAmountFilterPopup"),
         ("coinBrowserAmountFilterPopup",), leave=closes("coinBrowserAmountFilterPopup")),
    Stop("coin-menu", "wallet-settings", "A coin's actions", go_coin_menu, ("walletCoinContextMenu",)),
    Stop("coin-locked", "wallet-settings", "A locked coin", go_coin_locked, ("walletCoinsPage",), leave=leave_coin_locked),
    Stop("password", "wallet-settings", "Set a wallet password",
         wallet_settings_row("walletPasswordRow", "walletPasswordSettingsPage"), ("walletPasswordSettingsPage",)),
    Stop("password-visible", "wallet-settings", "Password visibility and mismatch", go_password_mismatch,
         ("walletPasswordSettingsPage",), leave=reset_wallet_settings, check=check_password_visible),
    Stop("descriptors", "wallet-settings", "Descriptors",
         wallet_settings_row("walletDescriptorsRow", "walletDescriptorsPage"), ("walletDescriptorsPage",), leave=reset_wallet_settings),
    Stop("descriptor-detail", "wallet-settings", "One descriptor", go_descriptor_detail, ("walletDescriptorDetailPage",),
         leave=reset_wallet_settings),
    Stop("sign-verify", "wallet-settings", "Sign and verify a message",
         wallet_settings_row("walletSignVerifyMessageRow", "signVerifyMessagePage"), ("signVerifyMessagePage",)),
    Stop("sign-message-result", "wallet-settings", "Message signed", go_sign_message_result,
         ("signMessageSignatureOutput",)),
    Stop("verify-message-result", "wallet-settings", "Message signature verified", go_verify_message_result,
         ("verifyMessageResultBanner",), leave=reset_wallet_settings),
    Stop("backup", "wallet-settings", "Back up the wallet", go_backup, ("backupWalletPopup",)),
    Stop("backup-watch-only", "wallet-settings", "Save a watch-only copy", go_backup_watch_only, ("backupWalletPopup",),
         leave=closes("backupWalletPopup")),
    Stop("backup-confirm", "wallet-settings", "Replace an existing wallet backup", go_backup_confirm,
         ("walletBackupOverwritePopup",), leave=leave_backup_confirm),
    # Add wallet
    Stop("type", "add-wallet", "Choose a wallet type", go_add_wallet, ("walletCreationTypePage",), leave=leave_add_wallet),
    Stop("create", "add-wallet", "Create a wallet", go_create_wallet_filled, ("createWalletFormPage",),
         check=check_add_wallet_create),
    Stop("created", "add-wallet", "Wallet created", go_wallet_created, ("walletCreationReadyPage",), leave=leave_wallet_created),
    Stop("wallet-closed", "wallet", "A closed wallet in the selector", go_wallet_closed,
         ("walletSelectSection_closed", "walletSelectItem_Vault"), leave=leave_wallet_closed),
    Stop("watch-only", "add-wallet", "Import a watch-only wallet from descriptors", go_watch_only_filled,
         ("createWalletFormPage",), check=check_add_wallet_watch_only),
    Stop("watch-only-created", "add-wallet", "Watch-only wallet created", go_watch_only_created,
         ("walletCreationReadyPage",), leave=leave_watch_only_created),
    Stop("receive", "watch-only", "Receive in a watch-only wallet", go_watch_only_receive, ("receivePage",)),
    Stop("unsigned-psbt", "watch-only", "Unsigned PSBT from a watch-only wallet", go_watch_only_unsigned_psbt,
         ("sendTransactionReviewPage", "sendTransactionReviewWarning"), leave=leave_watch_only_unsigned_psbt),
    Stop("external-signer", "add-wallet", "Set up an external signer",
         add_wallet_type("walletTypeExternalSigner", "externalSignerSetupPage"), ("externalSignerSetupPage",),
         leave=leave_add_wallet),
    Stop("import-error", "add-wallet", "A file that is not a wallet", import_wallet_file("bad_backup_path", "walletImportErrorPage"),
         ("walletImportErrorPage",), leave=leave_add_wallet, check=check_add_wallet_import_error),
    Stop("import-success", "add-wallet", "Wallet restored from a backup", import_wallet_file("backup_path", "importWalletSuccessPage"),
         ("importWalletSuccessPage",), leave=leave_import_success),
    # Settings
    Stop("external-signer", "settings", "External signer", settings_section("external-signer", "externalSignerSettingsPage"),
         ("externalSignerSettingsPage",)),
    Stop("display", "settings", "Display", settings_section("display", "displaySettingsPage"), ("displaySettingsPage",),
         check=check_settings_display),
    Stop("display-block-status-size", "settings", "Block status size options",
         display_picker("displayBlockStatusSizePickerButton", "displayBlockStatusSizePickerMenu"),
         ("displayBlockStatusSizePickerMenu",), leave=closes("displayBlockStatusSizePickerMenu")),
    Stop("display-money-font", "settings", "Money font options",
         display_picker("displayMoneyFontPickerButton", "displayMoneyFontPickerMenu"),
         ("displayMoneyFontPickerMenu",), leave=closes("displayMoneyFontPickerMenu")),
    Stop("transaction-urls", "settings", "Third-party transaction URLs", go_transaction_urls,
         ("thirdPartyTransactionUrlsInput",), leave=reset_settings_section("display")),
    Stop("transaction-explorer-link", "wallet", "Open a transaction in a block explorer", go_transaction_explorer_link,
         ("transactionExternalLinkPopup",), leave=leave_transaction_explorer_link),
    Stop("language", "settings", "Language", settings_subpage("display", "displaySettingsPage", "displayLanguageRow",
         "settingsLanguagePage"), ("settingsLanguagePage",), leave=reset_settings_section("display")),
    Stop("sats", "settings", "Amounts in satoshis", SATS_GO, ("activityListView",), leave=SATS_LEAVE),
    Stop("hidden-amounts", "settings", "Amounts hidden", HIDDEN_GO, ("activityListView",), leave=HIDDEN_LEAVE),
    Stop("window-behavior", "settings", "Window behavior", settings_section("window-behavior", "windowBehaviorSettingsPage"),
         ("windowBehaviorSettingsPage",)),
    Stop("storage", "settings", "Storage", settings_section("storage", "storageSettingsPage"), ("storageSettingsPage",)),
    Stop("connection", "settings", "Connection", settings_section("connection", "connectionSettingsPage"),
         ("connectionSettingsPage",)),
    Stop("proxy", "settings", "Proxy settings", settings_subpage("connection", "connectionSettingsPage",
         "proxySettingsRow", "proxySettingsPage"), ("proxySettingsPage",), leave=reset_settings_section("connection")),
    Stop("proxy-discard", "settings", "Discard or save proxy edits", go_proxy_discard,
         ("discardProxyChangesPopup", "discardProxyChangesSaveButton"), check=check_proxy_discard),
    Stop("connection-restart-notice", "settings", "Connection restart notice", go_connection_restart_notice,
         ("connectionSettingsPage", "connectionRestartNotice"), leave=leave_connection_restart_notice,
         check=check_connection_restart_notice),
    Stop("network-traffic", "settings", "Network traffic", settings_section("network-traffic", "networkTrafficSettingsPage"),
         ("networkTrafficSettingsPage",)),
    Stop("network-traffic-range", "settings", "Network traffic over 1 hour", go_network_traffic_range,
         ("networkTrafficSettingsPage",), leave=leave_network_traffic_range),
    Stop("mempool", "settings", "Mempool information", settings_section("mempool", "mempoolSummarySection"),
         ("mempoolSummarySection",)),
    Stop("rpc-console", "settings", "RPC console", go_console_with_output, ("rpcConsoleSettingsPage",),
         check=check_settings_rpc_console),
    Stop("console-autocomplete", "settings", "Console suggestions", go_console_autocomplete, ("consoleAutocompletePopup",),
         leave=leave_console_autocomplete),
    Stop("console-menu", "settings", "Console output actions", go_console_menu, ("consoleOutputMenu",),
         leave=closes("consoleOutputMenu")),
    Stop("console-wallet-rpc", "settings", "Wallet RPC in the console", go_console_wallet_rpc, ("rpcConsoleSettingsPage",)),
    Stop("debug-log", "settings", "Debug log", settings_section("debug-log", "debugLogView"), ("debugLogView",)),
    Stop("debug-log-filter", "settings", "Filter the debug log", debug_log_menu("debugLogFilterButton", "debugLogFilterMenu"),
         ("debugLogFilterMenu",), leave=closes("debugLogFilterMenu")),
    Stop("debug-log-options", "settings", "Debug log options", debug_log_menu("debugLogOptionsButton", "debugLogOptionsMenu"),
         ("debugLogOptionsMenu",), leave=closes("debugLogOptionsMenu")),
    Stop("about", "settings", "About", settings_section("about", "aboutSettingsPage"), ("aboutSettingsPage",),
         check=check_settings_about),
    Stop("external-link", "settings", "Open a web page", settings_subpage("about", "aboutSettingsPage", "aboutWebsiteRow",
         "aboutExternalLinkPopup"), ("aboutExternalLinkPopup",), leave=closes("aboutExternalLinkPopup")),
    Stop("developer", "settings", "Developer options", settings_subpage("about", "aboutSettingsPage", "aboutDeveloperRow",
         "settingsDeveloper"), ("settingsDeveloper",), leave=reset_settings_section("about")),
    Stop("design-system", "settings", "Design system", settings_subpage("display", "displaySettingsPage", "displayDesignSystemRow",
         "displayDesignSystemPage"), ("displayDesignSystemPage",),
         leave=lambda s: (reset_settings_section("display")(s), close_settings(s))),
]


# --- A payment request opened with no wallet --------------------------------

DESKTOP_PAYMENT = "bitcoin:bcrt1qdavt4j2sd7dlhqsavtnfxvzppw6k7qy97tmnu9?amount=0.01&label=Bakery&message=Order%2042"


def build_no_wallet(session):
    session.launch(positional=[DESKTOP_PAYMENT])
    session.gui.wait_for_object("desktopRequestsBar", timeout_ms=30000)


def restart_no_wallet(session):
    session.launch()
    session.gui.wait_for_property("walletBadge", "loading", False, timeout_ms=30000)


def go_discard_request(session):
    gui = session.gui
    if visible(session, "desktopPaymentRequestReview"):
        gui.click("paymentRequestReviewDiscardButton")
        gui.wait_for_property("desktopPaymentRequestReview", "visible", False)
    gui.wait_for_property("walletBadge", "loading", False, timeout_ms=30000)


def go_no_wallet_settings(session):
    open_settings(session, "wallet")


def go_no_wallet_add(session):
    session.gui.click("walletSettingsEmptyAction")
    session.gui.wait_for_property("walletCreationModal", "opened", True, timeout_ms=10000)


NO_WALLET = [
    Stop("payment-request", "no-wallet", "A payment request opened from outside", lambda s: s.gui.wait_for_property(
         "desktopPaymentRequestReview", "opened", True, timeout_ms=30000), ("desktopPaymentRequestReview",),
         check=check_no_wallet_payment_request),
    Stop("shell", "no-wallet", "No wallet yet", go_discard_request, ("desktopWalletsPage",), sparse=True),
    Stop("wallet-settings", "no-wallet", "Wallet settings without a wallet", go_no_wallet_settings, ("walletSettingsEmptyHeading",)),
    Stop("add-wallet", "no-wallet", "Add the first wallet", go_no_wallet_add, ("walletCreationModal",),
         leave=closes("walletCreationModal")),
]


# --- Node-only mode -----------------------------------------------------------

def build_node_only(session):
    session.launch()
    session.gui.wait_for_page("nodeRunner", timeout_ms=30000)


NODE_ONLY = [
    Stop("block-clock", "node-only", "The node without wallets", lambda s: s.gui.wait_for_page("nodeRunner"), ("nodeRunner",), sparse=True),
    Stop("peers", "node-only", "Peers", lambda s: (s.gui.click("peersTabButton"), s.gui.wait_for_page("peers")), ("peers",),
         leave=lambda s: (s.gui.click("peersBackButton"), s.gui.wait_for_page("nodeRunner"))),
    Stop("settings", "node-only", "Settings without wallets", lambda s: (s.gui.click("nodeSettingsButton"),
         s.gui.wait_for_page("settingsView", timeout_ms=10000)), ("settingsView",), check=check_node_only_settings),
]


# --- A pruned node with an old tip and no peers, then paused -----------------

def build_node_states(session):
    # Write prune into settings.json instead of CLI -prune so Storage settings
    # remain editable and the unprune confirmation flow can be exercised.
    Path(session.harness.gui_datadir, "regtest").mkdir(parents=True, exist_ok=True)
    session.harness.update_gui_settings({"prune": 550})
    session.launch()
    session.gui.wait_for_page("nodeRunner", timeout_ms=30000)
    # Blocks from three days ago leave the node in initial block download after a restart.
    session.rpc("setmocktime", [int(time.time()) - 3 * 24 * 60 * 60])
    descriptor = session.rpc("getdescriptorinfo", ["raw(51)"])["descriptor"]
    session.rpc("generatetodescriptor", [20, descriptor])
    session.rpc("setmocktime", [0])
    session.stop_gui()
    session.launch()
    session.gui.wait_for_page("nodeRunner", timeout_ms=30000)


def restart_node_states(session):
    session.launch()
    session.gui.wait_for_page("nodeRunner", timeout_ms=30000)


def go_node_paused(session):
    session.rpc("setnetworkactive", [False])
    session.gui.wait_for_property("blockClock", "paused", True, timeout_ms=10000)


def go_pruned_storage(session):
    gui = session.gui
    gui.click("nodeSettingsButton")
    gui.wait_for_page("settingsView", timeout_ms=10000)
    gui.click("settingsSidebar_storage")
    gui.wait_for_page("storageSettingsPage")


def go_unprune_confirm(session):
    gui = session.gui
    if not visible(session, "storageSettingsPage"):
        go_pruned_storage(session)
    gui.wait_for_property("pruneSwitch", "enabled", True, timeout_ms=10000)
    gui.click("pruneSwitch")
    gui.wait_for_property("unpruneConfirmationPopup", "opened", True, timeout_ms=10000)


def leave_unprune_confirm(session):
    if visible(session, "unpruneConfirmationCancel"):
        session.gui.click("unpruneConfirmationCancel")
    session.gui.wait_for_property("unpruneConfirmationPopup", "visible", False, timeout_ms=10000)


NODE_STATES = [
    Stop("finding-peers", "node-states", "Looking for peers, days behind", lambda s: s.gui.wait_for_page("nodeRunner"), ("blockClock",), sparse=True),
    Stop("finding-peers-details", "node-states", "Node information before syncing",
         lambda s: (s.gui.click("nodeInformationButton"), s.gui.wait_for_property("nodeInformationPopup", "opened", True)),
         ("nodeInformationPopup",), leave=closes("nodeInformationPopup")),
    Stop("paused", "node-states", "Network paused", go_node_paused, ("blockClock",), sparse=True),
    Stop("pruned-storage", "node-states", "Storage on a pruned node", go_pruned_storage, ("storageSettingsPage",)),
    Stop("unprune-confirm", "node-states", "Disable pruning confirmation", go_unprune_confirm,
         ("unpruneConfirmationPopup", "unpruneConfirmationCancel"), leave=leave_unprune_confirm),
]


# --- A startup that fails ------------------------------------------------------

def build_startup_error(session):
    missing = Path(session.harness.tmpdir) / "missing-drive"
    session.launch(extra_args=[f"-blocksdir={missing}"])
    session.gui.wait_for_property("initErrorHeading", "visible", True, timeout_ms=30000)


def go_startup_diagnostics(session):
    session.gui.click("startupDetailsButton")
    session.gui.wait_for_property("startupCompleteDiagnostics", "visible", True, timeout_ms=10000)
    session.wait_until(
        lambda: session.gui.get_property("startupCompleteDiagnostics", "count") > 0,
        "startup complete diagnostics rows",
        timeout=10,
    )


STARTUP_ERROR = [
    Stop("startup-error", "startup", "The node could not start", nothing, ("initErrorHeading",), expected_warnings=("",)),
    Stop("startup-error-details", "startup", "Startup details", go_startup_diagnostics,
         ("startupCompleteDiagnostics",), expected_warnings=("",)),
]


# --- A fatal error during shutdown -------------------------------------------

def build_fatal_error(session):
    from qml_wallet_test_lib import wait_for_rpc
    session.launch()
    wait_for_rpc(session.harness.gui_rpc_port)
    session.gui.wait_for_page("nodeRunner", timeout_ms=30000)
    session.resize()
    session.gui.close_window()
    session.gui.wait_for_page("shutdownPage", timeout_ms=15000)
    session.gui.wait_for_property("nodeFatalErrorPopup", "opened", True, timeout_ms=15000)


def go_fatal_diagnostics(session):
    session.gui.click("nodeFatalDetailsButton")
    session.gui.wait_for_property("nodeFatalCompleteDiagnostics", "visible", True, timeout_ms=10000)
    session.wait_until(
        lambda: session.gui.get_property("nodeFatalCompleteDiagnostics", "count") > 0,
        "fatal error complete diagnostics rows",
        timeout=10,
    )


def leave_fatal_error(session):
    if not visible(session, "nodeFatalShutdownButton"):
        return
    try:
        session.gui.click("nodeFatalShutdownButton")
    except ConnectionError:
        # Immediate process exit can close the test bridge before its reply.
        pass
    except QmlDriverError as err:
        if "Connection closed by test bridge" not in str(err):
            raise


FATAL_ERROR = [
    Stop("fatal-error", "fatal-error", "Fatal node error during shutdown", nothing,
         ("shutdownPage", "nodeFatalErrorPopup"), expected_warnings=("",)),
    Stop("fatal-error-diagnostics", "fatal-error", "Fatal error diagnostics", go_fatal_diagnostics,
         ("nodeFatalCompleteDiagnostics",), leave=leave_fatal_error, expected_warnings=("",), ends_process=True),
]


# --- An external signer -------------------------------------------------------

def build_signer(session):
    from interface_qml_external_signer import create_exact_signer, EXPECTED_STATUS_TEXT
    signer = create_exact_signer(session.harness)
    session.launch(cwd=session.harness.tmpdir)
    gui = session.gui
    gui.wait_for_property("walletBadge", "loading", False, timeout_ms=30000)
    open_settings(session, "external-signer")
    gui.wait_for_property("externalSignerPathInput", "visible", True, timeout_ms=10000)
    gui.set_text("externalSignerPathInput", signer)
    gui.click("externalSignerCheckDeviceButton")
    gui.wait_for_property("externalSignerDeviceRowValue", "text", EXPECTED_STATUS_TEXT, timeout_ms=30000)
    close_settings(session)


def restart_signer(session):
    session.launch(cwd=session.harness.tmpdir)
    session.gui.wait_for_property("walletBadge", "loading", False, timeout_ms=30000)


def go_signer_form(session):
    gui = session.gui
    go_add_wallet(session)
    gui.click("walletTypeExternalSigner")
    gui.wait_for_property("externalWalletNameInput", "visible", True, timeout_ms=10000)
    gui.wait_for_property("createExternalWalletButton", "enabled", True, timeout_ms=30000)


def go_signer_created(session):
    session.gui.click("createExternalWalletButton")
    session.gui.wait_for_page("externalWalletCreatedPage", timeout_ms=30000)


def leave_signer_created(session):
    from interface_qml_external_signer import EXPECTED_SIGNER_NAME
    session.gui.click("externalWalletCreatedDoneButton")
    session.gui.wait_for_property("walletBadge", "text", EXPECTED_SIGNER_NAME, timeout_ms=30000)


def go_signer_send_review(session):
    from interface_qml_external_signer import EXPECTED_SIGNER_NAME, setup_mock_wallet
    gui = session.gui
    if EXPECTED_SIGNER_NAME not in session.rpc("listwallets"):
        go_signer_form(session)
        go_signer_created(session)
        leave_signer_created(session)
    if "mock" not in session.rpc("listwallets"):
        setup_mock_wallet(session.harness.gui_rpc_port)
    select_wallet(session, EXPECTED_SIGNER_NAME)
    if gui.get_property("walletBadge", "balanceSatoshi") == 0:
        address = session.rpc("getnewaddress", ["", "bech32m"], wallet=EXPECTED_SIGNER_NAME)
        session.rpc("generatetoaddress", [101, address])
        wait_until(session, lambda: gui.get_property("walletBadge", "balanceSatoshi") > 0, "signer wallet balance")
    go_send(session)
    reset_send_form(session)
    gui.set_text("sendAddressInput", "bcrt1qdavt4j2sd7dlhqsavtnfxvzppw6k7qy97tmnu9")
    gui.set_text("sendAmountInput", "0.5")
    gui.wait_for_property("sendReviewButton", "enabled", True, timeout_ms=30000)
    gui.click("sendReviewButton")
    gui.wait_for_property("transactionReviewPopup", "opened", True, timeout_ms=30000)
    gui.wait_for_page("sendTransactionReviewPage")
    gui.wait_for_property("sendTransactionReviewPage", "detailsReady", True, timeout_ms=30000)
    gui.wait_for_property("sendTransactionReviewSignerButton", "visible", True, timeout_ms=15000)


def go_signer_send_approved(session):
    gui = session.gui
    if not visible(session, "sendTransactionReviewSignerButton"):
        go_signer_send_review(session)
    gui.wait_for_property("sendTransactionReviewSignerButton", "enabled", True, timeout_ms=15000)
    gui.click("sendTransactionReviewSignerButton")
    gui.wait_for_property("sendTransactionReviewController", "signerApprovalState", 2, timeout_ms=30000)


SIGNER = [
    Stop("device-found", "external-signer", "Signer device found", settings_section("external-signer", "externalSignerSettingsPage"),
         ("externalSignerDeviceRowValue",)),
    Stop("wallet-form", "external-signer", "Name an external signer wallet", go_signer_form, ("externalSignerWalletFormPage",)),
    Stop("wallet-created", "external-signer", "External signer wallet created", go_signer_created, ("externalWalletCreatedPage",),
         leave=leave_signer_created, check=check_signer_wallet_created),
    Stop("send-review", "external-signer", "Approve a payment on an external signer", go_signer_send_review,
         ("sendTransactionReviewPage", "sendTransactionReviewSignerButton")),
    Stop("send-approved", "external-signer", "Payment approved on external signer", go_signer_send_approved,
         ("sendTransactionReviewSignerStatus",), leave=closes("transactionReviewPopup"),
         check=check_signer_send_approved),
]


# --- A legacy wallet to migrate -----------------------------------------------

def legacy_daemon():
    from interface_qml_wallet_compat import find_legacy_bitcoind
    return find_legacy_bitcoind()


def build_legacy(session):
    harness = session.harness
    harness.start_source_node(binary=legacy_daemon(), extra_args=["-deprecatedrpc=create_bdb"])
    session.rpc("createwallet", {"wallet_name": "old-savings", "descriptors": False}, node="source")
    session.rpc("encryptwallet", [WALLET_PASSWORD], wallet="old-savings", node="source")
    backup = Path(harness.tmpdir) / "Old savings.dat"
    session.rpc("backupwallet", [str(backup)], wallet="old-savings", node="source")
    harness.stop_source_node()
    session.data["legacy_backup"] = str(backup)
    restart_wallet_shell(session)


def restart_wallet_shell(session):
    session.launch()
    session.gui.wait_for_property("walletBadge", "loading", False, timeout_ms=30000)


def go_migration_prompt(session):
    gui = session.gui
    session.harness.open_create_wallet_wizard()
    gui.set_text("importWalletPathField", session.data["legacy_backup"])
    gui.click("walletTypeImport")
    gui.wait_for_property("walletMigrationPopup", "opened", True, timeout_ms=30000)


def go_migration_password(session):
    session.gui.click("walletMigrationConfirmButton")
    session.gui.wait_for_property("walletMigrationPassphrasePopup", "opened", True, timeout_ms=30000)


def go_migrated(session):
    gui = session.gui
    gui.set_text("walletMigrationPassphraseField", WALLET_PASSWORD)
    gui.wait_for_property("walletMigrationPassphraseConfirmButton", "enabled", True)
    gui.click("walletMigrationPassphraseConfirmButton")
    gui.wait_for_page("importWalletSuccessPage", timeout_ms=60000)


LEGACY = [
    Stop("migration-prompt", "legacy-wallet", "Migrate a legacy wallet", go_migration_prompt, ("walletMigrationPopup",)),
    Stop("migration-password", "legacy-wallet", "The legacy wallet's password", go_migration_password,
         ("walletMigrationPassphrasePopup",)),
    Stop("migrated", "legacy-wallet", "Legacy wallet migrated", go_migrated, ("importWalletSuccessPage",),
         leave=lambda s: s.gui.click("importWalletSuccessOverviewButton")),
]


SCENES = [
    Scene("onboarding", "First start, before the node runs", build_onboarding,
          lambda s: build_onboarding(s), ONBOARDING, appearance="seeded", window="preInitWindow", exits_with_error=True),
    Scene("wallet", "A wallet with history, an encrypted wallet and a second node", build_wallet, restart_wallet, WALLET),
    Scene("no-wallet", "No wallet yet, and a payment request opened from outside", build_no_wallet, restart_no_wallet,
          NO_WALLET, appearance="seeded"),
    Scene("node-only", "Wallets disabled", build_node_only, build_node_only, NODE_ONLY, gui_args=("-disablewallet",),
          appearance="seeded"),
    Scene("node-states", "A pruned node days behind with no peers, then paused", build_node_states, restart_node_states, NODE_STATES,
          gui_args=("-disablewallet",), appearance="seeded"),
    Scene("startup-error", "A startup that fails", build_startup_error, build_startup_error, STARTUP_ERROR,
          gui_args=("-disablewallet",), appearance="seeded", window="", exits_with_error=True),
    Scene("fatal-error", "A fatal error during shutdown", build_fatal_error, build_fatal_error, FATAL_ERROR,
          gui_args=("-disablewallet", "-test-fatal-exception=shutdown"), appearance="seeded", exits_with_error=True),
    Scene("external-signer", "An external signer device", build_signer, restart_signer, SIGNER),
    Scene("legacy-wallet", "A legacy wallet backup to migrate", build_legacy, restart_wallet_shell, LEGACY,
          requires=lambda: None if legacy_daemon() else "needs BITCOIND_LEGACY or the official v28 bitcoind"),
]
