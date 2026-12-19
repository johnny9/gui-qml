# QML Test Automation Bridge

The test bridge is a lightweight IPC server embedded in `bitcoin-core-app` that
allows external test scripts to observe and drive the QML user interface. It is
designed for use with the Bitcoin Core functional test framework
(`BitcoinTestFramework`) and communicates over a Unix domain socket using
newline-delimited JSON messages.

The bridge is **test-only infrastructure** — it is compiled in only when
`ENABLE_TEST_AUTOMATION` is set at build time and activated only when the
`-test-automation` flag is passed at runtime.

## Building with the test bridge

```bash
cmake -B build -DENABLE_TEST_AUTOMATION=ON
cmake --build build
```

When `ENABLE_TEST_AUTOMATION=ON`:

- The `qml/test/` directory is included in the build.
- The `ENABLE_TEST_AUTOMATION` preprocessor macro is defined.
- `Qt6::Network` is linked (provides `QLocalServer` / `QLocalSocket`).

When `ENABLE_TEST_AUTOMATION=OFF` (the default), none of the test bridge code
is compiled into the binary.

## Running with the test bridge

```bash
# Specify a socket path explicitly
./build/bin/bitcoin-core-app -test-automation=/tmp/test_bridge.sock

# Or use the default path (<datadir>/test_bridge.sock)
./build/bin/bitcoin-core-app -test-automation
```

For headless CI environments, combine with the Qt offscreen platform:

```bash
QT_QPA_PLATFORM=offscreen ./build/bin/bitcoin-core-app -test-automation=/tmp/test_bridge.sock
```

## Architecture

```
┌─────────────────────────────────────┐
│  Python functional test             │
│  (BitcoinTestFramework subclass)    │
│                                     │
│  ┌──────────┐    ┌───────────────┐  │
│  │ JSON-RPC │    │ QmlDriver     │  │
│  │ (backend │    │ (UI actions   │  │
│  │  state)  │    │  via socket)  │  │
│  └────┬─────┘    └──────┬────────┘  │
└───────┼─────────────────┼───────────┘
        │                 │
        ▼                 ▼
┌─────────────────────────────────────┐
│  bitcoin-core-app                   │
│                                     │
│  ┌──────────┐    ┌───────────────┐  │
│  │ RPC      │    │ TestBridge    │  │
│  │ server   │    │ (QLocalServer │  │
│  │          │    │  JSON IPC)    │  │
│  └──────────┘    └───────────────┘  │
└─────────────────────────────────────┘
```

Two channels work together in functional tests:

- **JSON-RPC** (already exists) — set up backend state: create wallets, fund
  addresses, generate blocks.
- **Test bridge socket** (new) — observe and drive the QML UI.

## Protocol

The test bridge accepts **newline-delimited JSON** commands over a Unix domain
socket and returns a single JSON response line for each command.

### Commands

#### `get_current_page`

Returns the `objectName` (or QML class name) of the current page shown in the
main `StackView`.

```json
→ {"cmd": "get_current_page"}
← {"page": "CreateWalletWizard"}
```

#### `get_property`

Reads an arbitrary property from a named QML object. `QColor` values are
serialized as `#aarrggbb` strings.

```json
→ {"cmd": "get_property", "objectName": "importButton", "prop": "visible"}
← {"value": true}
```

#### `get_scene_rect`

Returns the scene-coordinate bounds of a named visual QML item and the window
dimensions.

```json
→ {"cmd": "get_scene_rect", "objectName": "headerBar"}
← {"ok": true, "x": 0, "y": 0, "width": 1280, "height": 68, "right": 1280, "bottom": 68, "centerX": 640, "centerY": 34, "visible": true, "windowWidth": 1280, "windowHeight": 800}
```

#### `click`

Simulates a click on a named QML object. Tests should prefer this command over
invoking control signals directly because it exercises the UI path more like a
user action. The bridge tries these strategies in order:

1. Invoke `click()` or `trigger()` if the control exposes either method.
2. Synthesize mouse press/release events at the item center.
3. As a last resort, invoke raw user-action methods/signals such as `toggle()`,
   `toggled()`, or `clicked()`.

```json
→ {"cmd": "click", "objectName": "importButton"}
← {"ok": true}
```

#### `set_text`

Sets the `text` property on a named QML object (e.g., `TextField`).

```json
→ {"cmd": "set_text", "objectName": "walletNameField", "text": "my_wallet"}
← {"ok": true}
```

#### `get_text`

Reads the `text` property from a named QML object.

```json
→ {"cmd": "get_text", "objectName": "errorLabel"}
← {"text": "File not found"}
```

#### `invoke`

Invokes a method or signal on a named QML object. Use this for explicit helper
methods or non-UI actions. Do not use it as a substitute for user interaction:
invoking a signal directly, such as `clicked()`, can bypass QML handlers or
intermediate control behavior that would run during a real click. Prefer
`click`, `set_text`, `key_click`, and other user-like commands when a test is
asserting UI behavior.

```json
→ {"cmd": "invoke", "objectName": "testHelper", "method": "resetState"}
← {"ok": true}
```

#### `wait_for_page`

Blocks until the named QML object exists and is visible, or the timeout
expires. The bridge processes Qt events while waiting so the UI can update.

```json
→ {"cmd": "wait_for_page", "page": "ImportReview", "timeout": 5000}
← {"ok": true}
```

If the timeout is reached:

```json
← {"error": "Timed out waiting for page: ImportReview"}
```

#### `context_click`

Right-clicks an object, or a row of a list view and a named child of it, to
open its context menu.

```json
→ {"cmd": "context_click", "objectName": "activityListView", "index": 0, "childObjectName": "activityRowOpenButton"}
← {"ok": true}
```

#### `truncated_texts`

Lists visible text items, in shown windows, whose text is cut off. `location`
names the item, or its nearest named ancestor and its type.

```json
→ {"cmd": "truncated_texts"}
← {"ok": true, "texts": [{"location": "sendForm/QQuickText", "text": "Network fee", "width": 64}]}
```

#### `layout_issues`

Audits visible `QQuickText`, `QQuickTextInput` and non-scrollable
`QQuickTextEdit` items across shown windows for three layout defects:

- `text_clipped` — un-elided horizontal overflow (`elide == Qt::ElideNone`) or
  vertical overflow that is not absorbed inside an immediate padded button,
  delegate or `TextField` host (`overflowX`, `overflowY`, `width`, `height`).
- `container_overflow` — painted text extending outside its enclosing leaf
  `Control`, `Popup` or floating `Tooltip` bounds (`container`, `overflow`).
- `text_overlap` — two visible text bounding boxes intersecting on the same
  window or overlay layer (`otherLocation`, `otherText`, `overlapWidth`,
  `overlapHeight`).

Hidden, zero-opacity and scrolled-off `Flickable` items are ignored, and
`QQuickPopupItem` and `Tooltip` overlays are audited on separate layers from
the page underneath.

```json
→ {"cmd": "layout_issues"}
← {"ok": true, "issues": [
     {"kind": "text_clipped", "location": "amountStaticText", "text": "0.00000000 to 50.00000000 BTC", "overflowX": 48.8, "overflowY": 0, "width": 284, "height": 29},
     {"kind": "container_overflow", "location": "amountStaticText", "container": "ContextMenu", "text": "0.00000000 to 50.00000000 BTC", "overflow": 30.8}
   ]}
```

#### `list_objects`

Returns all QML objects in the tree that have a non-empty `objectName`.
Useful for debugging and discovering available targets.

```json
→ {"cmd": "list_objects"}
← {"objects": [
     {"objectName": "main", "className": "PageStack"},
     {"objectName": "importButton", "className": "PrimaryButton_QMLTYPE_42"},
     ...
   ]}
```

### Error responses

All commands may return an error response instead of their normal result:

```json
← {"error": "Object not found: someButton"}
```

## Python client — `QmlDriver`

A ready-to-use Python client is provided at `test/functional/qml_driver.py`.

```python
from qml_driver import QmlDriver

gui = QmlDriver("/tmp/test_bridge.sock")

gui.click("importWalletButton")
gui.wait_for_page("ImportWallet")
gui.set_text("walletNameField", "my_wallet")

page = gui.get_current_page()
text = gui.get_text("errorLabel")
visible = gui.get_property("importButton", "visible")
objects = gui.list_objects()

gui.close()
```

The driver retries the initial connection for up to 30 seconds (configurable
via the `timeout` constructor parameter), which allows it to connect even if
the GUI process hasn't finished starting yet.

All commands raise `QmlDriverError` on failure.

## Running tests

The 11 `interface_qml_*.py` suites in `test/functional/` launch fresh GUI
processes and report named scenarios with their feature-introduction stages.
See [integration test ownership](integration-testing.md#functional-scenarios-by-stage)
for the full mapping.

```bash
python3 test/functional/interface_qml_startup.py --list
python3 test/functional/interface_qml_startup.py --case bridge-protocol
python3 test/functional/interface_qml_startup.py --stage 2
python3 test/functional/interface_qml_wallet_sending.py --stage 7
python3 test/functional/interface_qml_shutdown.py --case 'fatal-*'
```

`--list` emits JSON without launching the GUI. `--stage` selects scenarios
introduced in that exact stage, and may be repeated. `--case` accepts exact names
or wildcard patterns and may also be repeated. Combining them selects their
intersection; an invalid or empty selection fails before launching a process.
Omitting both runs every scenario in that suite. `--save-screenshots` enables
checkpoints for journeys that support them. `--socket-path PATH` attaches a
single attachable scenario (for example, `interface_qml_startup.py --case
bridge-protocol --socket-path /tmp/test_bridge.sock`) to an already-running GUI
automation socket instead of launching a new process; multi-scenario and
non-attachable selections are rejected before launch.

The harness uses the selected `QT_QPA_PLATFORM`, software rendering, temporary
profiles and short automation socket paths. Each scenario owns its setup and
cleanup, so it can run independently. Successful shared smoke/startup lifetimes
check process exit status and stderr, including intermediate restarts. Dependency
skips are reported explicitly with their scenario name and stage.

## Screen tour

`test/functional/qml_tour.py` walks the user-facing screens and saves a
screenshot of each, for documentation, visual review and a quick sanity check.
The route, in `test/functional/qml_tour_route.py`, is a list of scenes. Each
scene starts its own GUI with the fixture its stops need:

| Scene | Fixture | Shows |
|---|---|---|
| `onboarding` | first start, before the node runs | every onboarding page and popup, proxy settings, a data directory another process holds |
| `wallet` | a wallet with payments both ways, an encrypted wallet, a second node as peer and counterparty, unconfirmed payments, a banned address, PSBT and backup files | node, peers and their menus, Activity with its filters, custom date calendar, menus and CSV export, transaction details, speed up and replacement, Receive and saved, edited and paid requests, Send with options, coin selection, fees, review and PSBTs, password prompts, wallet settings, add-wallet outcomes, every settings section including proxy save/discard and restart notices |
| `no-wallet` | no wallet, and a `bitcoin:` URI given at launch | the payment request review, the empty shell and settings, adding the first wallet |
| `node-only` | `-disablewallet` | the node runner, peers and settings without wallets |
| `node-states` | a pruned node whose tip is days old, with no peers | looking for peers, node details, a paused network, pruned storage, unprune confirmation |
| `startup-error` | a missing `-blocksdir` | the startup error and its details |
| `external-signer` | the mock signer from `interface_qml_external_signer.py` | a detected device, naming and creating its wallet |
| `legacy-wallet` | a legacy wallet backup made with `BITCOIND_LEGACY` (v28) | the migration prompt, its password and the result; skipped without that daemon |

Add a stop when a user-facing screen or state is added. A stop navigates from
where the previous one left the app, using what a user clicks, and its
`leave` closes what it opened.

```bash
python3 test/functional/qml_tour.py --list
python3 test/functional/qml_tour.py --out build/qml-tour
python3 test/functional/qml_tour.py --variants all --out build/qml-tour
python3 test/functional/qml_tour.py --stops 'wallet/*,settings/display'
```

A stop fails when an expected object is not shown, when the GUI writes an
unexpected warning while it runs, when the screenshot is blank (stops on
mostly empty screens say so), when a per-stop `check` assertion fails, or when
unallowed cut-off text or layout issues are reported (pass
`--allow-visual-issues` to list visual audit items for review without failing
stops). At the end of a scene the GUI must exit cleanly, unless the scene is
about an error. After a failed stop the tour starts the GUI again on the same
fixture and goes on, so one report shows every failure. Addresses, keys and
txids are exempt from cut-off checks since they elide by design.

Variants run every scene: `default` (dark, English, 1280x800), `light`, `rtl`
(Arabic), `large-text` and `minimum` (the smallest window). The wallet scenes
change appearance through the Display settings; scenes without them have it
written before the GUI starts. The output holds one folder of screenshots per
variant, `manifest.json` with every stop's result, image statistics,
cut-off texts and layout issues, and `index.html`, a contact sheet. Run the
tour locally on demand rather than as a CI gate.

Screenshots are not compared with saved images: fonts, Qt versions and
dates change pixels between runs. Compare two reports by eye, or by the
manifests' statistics.

Not shown: the shutdown page, which closes before a screenshot on regtest;
the quit prompt during a wallet import, which needs an import that stays busy;
and the native menu bar (`Qt.labs.platform`), which the operating system draws outside the window.

The tour uses five bridge additions: `save_screenshot` also reports
`sampledColors` and `dominantFraction` (the share of the most common colour in
a sampled grid), `get_scene_rect` returns scene bounds for layout assertions,
`truncated_texts` lists visible text items whose text is cut off, `layout_issues`
audits un-elided clipping, container overflow, non-scrollable window overflow
and same-layer text overlap, and `context_click` right-clicks an object or a
list row to open its context menu.

For interactive inspection, start an application with the bridge enabled and
connect using the Python driver:

```bash
./build/bin/bitcoin-core-app -test-automation=/tmp/test_bridge.sock
```

```python
from qml_driver import QmlDriver
with_driver = QmlDriver("/tmp/test_bridge.sock")
print(with_driver.list_objects())
with_driver.close()
```

The functional suites own their processes. The lower-level `QmlTestHarness`
continues to support attaching through its `socket_path` constructor argument.

## Prerequisite: `objectName` annotations

The test bridge locates QML elements by their `objectName` property. Every
interactive element that tests need to access **must** have an `objectName`
set:

```qml
PrimaryButton {
    objectName: "importWalletButton"
    text: qsTr("Import wallet")
    onClicked: root.push(importWallet)
}

TextField {
    objectName: "walletNameField"
}

CoreText {
    objectName: "importErrorLabel"
}
```

When adding new QML pages or controls, include `objectName` for any element
that a test might need to interact with or inspect.

### Onboarding pages

The following `objectName` values are set on the onboarding flow pages and
their buttons:

| Page | `objectName` | Button `objectName` |
|---|---|---|
| OnboardingCover | `onboardingCover` | `onboardingCoverButton` |
| OnboardingStrengthen | `onboardingStrengthen` | `onboardingStrengthenButton` |
| OnboardingBlockclock | `onboardingBlockclock` | `onboardingBlockclockButton` |
| OnboardingStorageLocation | `onboardingStorageLocation` | `onboardingStorageLocationButton` |
| OnboardingStorageAmount | `onboardingStorageAmount` | `onboardingStorageAmountButton` |
| OnboardingConnection | `onboardingConnection` | `onboardingConnectionButton` |

## Source files

| File | Description |
|---|---|
| `qml/test/testbridge.h` | `TestBridge` class declaration |
| `qml/test/testbridge.cpp` | `TestBridge` implementation |
| `qml/bitcoin.cpp` | Integration point (`-test-automation` arg, bridge init) |
| `CMakeLists.txt` | `ENABLE_TEST_AUTOMATION` option and conditional compilation |
| `test/functional/qml_driver.py` | Python `QmlDriver` client |
| `test/functional/qml_test_harness.py` | Shared test harness (launch / attach, cleanup, tree dump) |
| `test/functional/qml_scenarios.py` | Named scenario selection and stage reporting |
| `test/functional/interface_qml_startup.py` | Bridge protocol, onboarding and startup process scenarios |
| `test/functional/qml_tour.py` | Screen tour: fixture, variants, checks and report |
| `test/functional/qml_tour_route.py` | The tour's stops, one per screen or state |

## Security considerations

- The test bridge is **never compiled** in default builds (`ENABLE_TEST_AUTOMATION` defaults to `OFF`).
- Even when compiled in, it is **never activated** unless `-test-automation` is explicitly passed.
- The Unix domain socket is local-only and subject to filesystem permissions.
- Release builds and CI artifact builds should **not** enable `ENABLE_TEST_AUTOMATION`.
